/* libfuseboxoverlay.so: in a game FuseBox starts from Steam, before Steam's overlay
 * (LD_PRELOAD; inject_overlay). The overlay takes its keys and mouse from Xlib, and
 * draws only on X windows it saw made by Xlib; games that use neither don't get it:
 * - Wayland's: what Wayland tells the game of its keyboard and mouse is told to the
 *   overlay too, as events of a 1x1 X window of this one's own (by Xwayland), which
 *   Steam is told is the game's (libwayland's listeners of keyboards and mice are
 *   wrapped).
 * - X11's by xcb (Qt's): its windows are told to Steam as of the kind it draws on
 *   unseen (Wayland's), and its keys and mouse as xcb gives them are told to the
 *   overlay the same way.
 * - A Flatpak's (started by inject_flatpak): the overlay is told it's in Steam's
 *   pid namespace and its pid there.
 * - Controllers the game reads itself: the overlay keeps them from it while it's
 *   open, but only those it saw opened by open, not by open64.
 * What the overlay takes (its key, and all while it's open), the game isn't told.
 * Nothing of any game in particular. Steam's functions used are its own, not made
 * for others: where they aren't, the game is told all, as without this. */
#define _GNU_SOURCE
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/Xutil.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/un.h>
#include <unistd.h>

#define HOOK __attribute__((visibility("default")))

/* libwayland-client's, as its headers have them. */
struct wl_proxy;
struct wl_surface;
struct wl_array
{
   size_t size, alloc;
   void *data;
};
typedef int32_t wl_fixed_t;
typedef void (*listener_fn)(void);

/* Steam's: a window's kind (2: Xlib's), and the overlay's look at events. */
typedef void (*set_window_type_fn)(uintptr_t window, int type);
typedef Bool (*check_if_event_fn)(Display *display, XEvent *event,
      Bool (*match)(Display *, XEvent *, XPointer), XPointer arg);

/* Wayland's buttons (linux/input-event-codes.h). */
#define BTN_LEFT 0x110
#define BTN_RIGHT 0x111
#define BTN_MIDDLE 0x112
#define BTN_SIDE 0x113
#define BTN_EXTRA 0x114
/* A wheel's notch in wl_pointer.axis's units. */
#define NOTCH 10.0
#define WRAPS 32

enum kind
{
   KEYBOARD,
   POINTER,
   SCALE
};

/* A proxy whose listener is this one's: the game's listener and data. */
struct wrap
{
   struct wl_proxy *proxy;
   enum kind kind;
   const listener_fn *listener;
   void *data;
};

static pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
static struct wrap wraps[WRAPS];

static int (*real_add_listener)(struct wl_proxy *, const listener_fn *, void *);
static const void *(*real_get_listener)(struct wl_proxy *);
static void *(*real_get_user_data)(struct wl_proxy *);
static void (*real_set_user_data)(struct wl_proxy *, void *);
static void (*real_destroy)(struct wl_proxy *);
static const char *(*real_get_class)(struct wl_proxy *);
static uint32_t (*real_get_version)(struct wl_proxy *);

/* ---- The X window -------------------------------------------------------- */

static struct
{
   /* 0: not tried, 1: works, -1: can't. */
   int state;
   Display *display;
   Window window, root;
   unsigned long serial;
   check_if_event_fn check;
   int (*put_back)(Display *, XEvent *);
   int (*pending)(Display *);
   int (*next)(Display *, XEvent *);
   int (*define_cursor)(Display *, Window, Cursor);
   /* Modifiers and buttons held, as X has them. */
   unsigned state_mask, buttons;
   int x, y;
   double scale, wheel[2];
   bool focused;
} x;

struct match
{
   unsigned long serial;
   Window window;
   int type;
};

static Bool matches(Display *display, XEvent *e, XPointer arg)
{
   const struct match *m = (const struct match *)arg;

   (void)display;
   return e->xany.serial == m->serial && e->xany.window == m->window && e->type == m->type;
}

static bool from_steam(void *f)
{
   Dl_info info;

   return f && dladdr(f, &info) && info.dli_fname && strstr(info.dli_fname, "gameoverlayrenderer");
}

/* Steam's own function, not libX11's nor this one's (where this one is first). */
static void *steams(const char *name)
{
   void *f = dlsym(RTLD_DEFAULT, name);

   if (!from_steam(f))
      f = dlsym(RTLD_NEXT, name);
   return from_steam(f) ? f : NULL;
}

static bool start_x(void)
{
   XSetWindowAttributes a;
   XClassHint hint;
   set_window_type_fn set_type;
   const char *id = getenv("SteamGameId");
   char name[64];
   long pid = (long)getpid();
   void *x11;

   if (x.state)
      return x.state > 0;
   x.state = -1;
   x.scale = 1;
   if (!getenv("DISPLAY") || !(x11 = dlopen("libX11.so.6", RTLD_NOW | RTLD_GLOBAL))
         || !(x.check = (check_if_event_fn)steams("XCheckIfEvent"))
         || !(set_type = (set_window_type_fn)steams("VulkanSteamOverlaySetWindowType"))
         || !(x.put_back = (int (*)(Display *, XEvent *))dlsym(x11, "_XPutBackEvent"))
         || !(x.pending = (int (*)(Display *))dlsym(x11, "XPending"))
         || !(x.next = (int (*)(Display *, XEvent *))dlsym(x11, "XNextEvent"))
         || !(x.define_cursor = (int (*)(Display *, Window, Cursor))dlsym(x11, "XDefineCursor")))
      return false;
   XInitThreads();
   if (!(x.display = XOpenDisplay(NULL)))
      return false;
   x.root = DefaultRootWindow(x.display);
   memset(&a, 0, sizeof(a));
   a.override_redirect = True;
   a.event_mask = KeyPressMask | KeyReleaseMask | ButtonPressMask | ButtonReleaseMask
      | PointerMotionMask | FocusChangeMask;
   /* Out of sight, never drawn on. */
   x.window = XCreateWindow(x.display, x.root, -1, -1, 1, 1, 0, CopyFromParent, InputOutput,
         CopyFromParent, CWOverrideRedirect | CWEventMask, &a);
   if (!x.window)
      return false;
   snprintf(name, sizeof(name), "steam_app_%s", id && id[0] ? id : "0");
   hint.res_name = hint.res_class = name;
   XSetClassHint(x.display, x.window, &hint);
   XStoreName(x.display, x.window, name);
   XChangeProperty(x.display, x.window, XInternAtom(x.display, "_NET_WM_PID", False), XA_CARDINAL,
         32, PropModeReplace, (unsigned char *)&pid, 1);
   set_type((uintptr_t)x.window, 2);
   XMapWindow(x.display, x.window);
   XSync(x.display, False);
   x.state = 1;
   return true;
}

/* Shown to the overlay; true if it took it. */
static bool forward(XEvent *e)
{
   struct match m;
   XEvent got;

   e->xany.display = x.display;
   e->xany.window = x.window;
   e->xany.send_event = False;
   e->xany.serial = ++x.serial;
   m.serial = e->xany.serial;
   m.window = x.window;
   m.type = e->type;
   XLockDisplay(x.display);
   /* What Xwayland sent of its own is no one's. */
   while (x.pending(x.display))
      x.next(x.display, &got);
   x.put_back(x.display, e);
   XUnlockDisplay(x.display);
   return !x.check(x.display, &got, matches, (XPointer)&m);
}

static bool input(int type, uint32_t time, unsigned code)
{
   XEvent e;

   memset(&e, 0, sizeof(e));
   e.type = type;
   /* KeyEvent, ButtonEvent and MotionEvent begin alike. */
   e.xkey.root = x.root;
   e.xkey.time = time;
   e.xkey.x = e.xkey.x_root = x.x;
   e.xkey.y = e.xkey.y_root = x.y;
   e.xkey.state = x.state_mask | x.buttons;
   e.xkey.same_screen = True;
   if (type == KeyPress || type == KeyRelease)
      e.xkey.keycode = code;
   else if (type == ButtonPress || type == ButtonRelease)
      e.xbutton.button = code;
   return forward(&e);
}

/* own: the X window gets X's focus too (Wayland's game: X's is no one's then).
 * Not where the game is X's: it's the game's. */
static void focus(bool in, bool own)
{
   XEvent e;
   Window had;
   int revert;

   if (x.focused == in)
      return;
   x.focused = in;
   if (!in)
      x.buttons = 0;
   if (own && in)
      XSetInputFocus(x.display, x.window, RevertToParent, CurrentTime);
   else if (own)
   {
      XGetInputFocus(x.display, &had, &revert);
      if (had == x.window)
         XSetInputFocus(x.display, PointerRoot, RevertToPointerRoot, CurrentTime);
   }
   XFlush(x.display);
   memset(&e, 0, sizeof(e));
   e.type = in ? FocusIn : FocusOut;
   e.xfocus.mode = NotifyNormal;
   e.xfocus.detail = NotifyNonlinear;
   forward(&e);
}

/* ---- The wrapped listeners ------------------------------------------------ */

#define GAME(w, i, type) ((type)(w)->listener[i])

/* wl_keyboard */
static void kb_keymap(void *data, struct wl_proxy *p, uint32_t format, int32_t fd, uint32_t size)
{
   struct wrap *w = data;
   GAME(w, 0, void (*)(void *, struct wl_proxy *, uint32_t, int32_t, uint32_t))(w->data, p, format,
         fd, size);
}

static void kb_enter(void *data, struct wl_proxy *p, uint32_t serial, struct wl_surface *s,
      struct wl_array *keys)
{
   struct wrap *w = data;

   pthread_mutex_lock(&lock);
   if (start_x())
      focus(true, true);
   pthread_mutex_unlock(&lock);
   GAME(w, 1, void (*)(void *, struct wl_proxy *, uint32_t, struct wl_surface *, struct wl_array *))(
         w->data, p, serial, s, keys);
}

static void kb_leave(void *data, struct wl_proxy *p, uint32_t serial, struct wl_surface *s)
{
   struct wrap *w = data;

   pthread_mutex_lock(&lock);
   if (x.state > 0)
      focus(false, true);
   pthread_mutex_unlock(&lock);
   GAME(w, 2, void (*)(void *, struct wl_proxy *, uint32_t, struct wl_surface *))(w->data, p, serial,
         s);
}

static void kb_key(void *data, struct wl_proxy *p, uint32_t serial, uint32_t time, uint32_t key,
      uint32_t state)
{
   struct wrap *w = data;
   bool taken = false;

   pthread_mutex_lock(&lock);
   /* X's keycodes are evdev's and 8. */
   if (x.state > 0 && key + 8 <= 255)
      taken = input(state ? KeyPress : KeyRelease, time, key + 8);
   pthread_mutex_unlock(&lock);
   /* A release always: the game mustn't think a key is held. */
   if (!taken || !state)
      GAME(w, 3, void (*)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t))(w->data,
            p, serial, time, key, state);
}

static void kb_modifiers(void *data, struct wl_proxy *p, uint32_t serial, uint32_t depressed,
      uint32_t latched, uint32_t locked, uint32_t group)
{
   struct wrap *w = data;

   pthread_mutex_lock(&lock);
   /* xkb's first eight are X's: Shift, Lock, Control, Mod1-5. */
   x.state_mask = (depressed | latched | locked) & 0xff;
   pthread_mutex_unlock(&lock);
   GAME(w, 4, void (*)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t,
         uint32_t))(w->data, p, serial, depressed, latched, locked, group);
}

static void kb_repeat_info(void *data, struct wl_proxy *p, int32_t rate, int32_t delay)
{
   struct wrap *w = data;
   GAME(w, 5, void (*)(void *, struct wl_proxy *, int32_t, int32_t))(w->data, p, rate, delay);
}

static const listener_fn keyboard[] = { (listener_fn)kb_keymap, (listener_fn)kb_enter,
   (listener_fn)kb_leave, (listener_fn)kb_key, (listener_fn)kb_modifiers,
   (listener_fn)kb_repeat_info };

/* wl_pointer */
static void at(wl_fixed_t sx, wl_fixed_t sy)
{
   /* Surface units to the picture's pixels, which the overlay draws in. */
   x.x = (int)(sx / 256.0 * x.scale);
   x.y = (int)(sy / 256.0 * x.scale);
}

static void pt_enter(void *data, struct wl_proxy *p, uint32_t serial, struct wl_surface *s,
      wl_fixed_t sx, wl_fixed_t sy)
{
   struct wrap *w = data;

   pthread_mutex_lock(&lock);
   at(sx, sy);
   pthread_mutex_unlock(&lock);
   GAME(w, 0, void (*)(void *, struct wl_proxy *, uint32_t, struct wl_surface *, wl_fixed_t,
         wl_fixed_t))(w->data, p, serial, s, sx, sy);
}

static void pt_leave(void *data, struct wl_proxy *p, uint32_t serial, struct wl_surface *s)
{
   struct wrap *w = data;
   GAME(w, 1, void (*)(void *, struct wl_proxy *, uint32_t, struct wl_surface *))(w->data, p, serial,
         s);
}

static void pt_motion(void *data, struct wl_proxy *p, uint32_t time, wl_fixed_t sx, wl_fixed_t sy)
{
   struct wrap *w = data;
   bool taken = false;

   pthread_mutex_lock(&lock);
   at(sx, sy);
   if (x.state > 0 && x.focused)
      taken = input(MotionNotify, time, 0);
   pthread_mutex_unlock(&lock);
   if (!taken)
      GAME(w, 2, void (*)(void *, struct wl_proxy *, uint32_t, wl_fixed_t, wl_fixed_t))(w->data, p,
            time, sx, sy);
}

static unsigned x_button(uint32_t button)
{
   switch (button)
   {
   case BTN_LEFT: return Button1;
   case BTN_MIDDLE: return Button2;
   case BTN_RIGHT: return Button3;
   case BTN_SIDE: return 8;
   case BTN_EXTRA: return 9;
   default: return 0;
   }
}

static void pt_button(void *data, struct wl_proxy *p, uint32_t serial, uint32_t time,
      uint32_t button, uint32_t state)
{
   struct wrap *w = data;
   unsigned b = x_button(button);
   bool taken = false;

   pthread_mutex_lock(&lock);
   if (x.state > 0 && x.focused && b)
   {
      taken = input(state ? ButtonPress : ButtonRelease, time, b);
      if (b <= Button3)
      {
         unsigned bit = Button1Mask << (b - Button1);
         x.buttons = state ? x.buttons | bit : x.buttons & ~bit;
      }
   }
   pthread_mutex_unlock(&lock);
   if (!taken || !state)
      GAME(w, 3, void (*)(void *, struct wl_proxy *, uint32_t, uint32_t, uint32_t, uint32_t))(w->data,
            p, serial, time, button, state);
}

static void pt_axis(void *data, struct wl_proxy *p, uint32_t time, uint32_t axis, wl_fixed_t value)
{
   struct wrap *w = data;
   bool taken = false;

   pthread_mutex_lock(&lock);
   if (x.state > 0 && x.focused && axis <= 1)
   {
      x.wheel[axis] += value / 256.0;
      /* A notch is a press and release of X's buttons 4-7. */
      while (x.wheel[axis] >= NOTCH || x.wheel[axis] <= -NOTCH)
      {
         bool down = x.wheel[axis] > 0;
         unsigned b = axis == 0 ? (down ? 5 : 4) : (down ? 7 : 6);
         x.wheel[axis] += down ? -NOTCH : NOTCH;
         taken = input(ButtonPress, time, b) | input(ButtonRelease, time, b);
      }
   }
   pthread_mutex_unlock(&lock);
   if (!taken)
      GAME(w, 4, void (*)(void *, struct wl_proxy *, uint32_t, uint32_t, wl_fixed_t))(w->data, p, time,
            axis, value);
}

/* The rest, as the game has them: arguments of 32 bits at most, and as many. */
#define PASS(name, i) \
   static void name(void *data, struct wl_proxy *p, uint32_t a, uint32_t b) \
   { \
      struct wrap *w = data; \
      GAME(w, i, void (*)(void *, struct wl_proxy *, uint32_t, uint32_t))(w->data, p, a, b); \
   }
static void pt_frame(void *data, struct wl_proxy *p)
{
   struct wrap *w = data;
   GAME(w, 5, void (*)(void *, struct wl_proxy *))(w->data, p);
}
static void pt_axis_source(void *data, struct wl_proxy *p, uint32_t source)
{
   struct wrap *w = data;
   GAME(w, 6, void (*)(void *, struct wl_proxy *, uint32_t))(w->data, p, source);
}
PASS(pt_axis_stop, 7)
static void pt_axis_discrete(void *data, struct wl_proxy *p, uint32_t axis, int32_t discrete)
{
   struct wrap *w = data;
   GAME(w, 8, void (*)(void *, struct wl_proxy *, uint32_t, int32_t))(w->data, p, axis, discrete);
}
static void pt_axis_value120(void *data, struct wl_proxy *p, uint32_t axis, int32_t value)
{
   struct wrap *w = data;
   GAME(w, 9, void (*)(void *, struct wl_proxy *, uint32_t, int32_t))(w->data, p, axis, value);
}
PASS(pt_axis_relative_direction, 10)

static const listener_fn pointer[] = { (listener_fn)pt_enter, (listener_fn)pt_leave,
   (listener_fn)pt_motion, (listener_fn)pt_button, (listener_fn)pt_axis, (listener_fn)pt_frame,
   (listener_fn)pt_axis_source, (listener_fn)pt_axis_stop, (listener_fn)pt_axis_discrete,
   (listener_fn)pt_axis_value120, (listener_fn)pt_axis_relative_direction };

/* wp_fractional_scale_v1: how many pixels a surface unit is. */
static void preferred_scale(void *data, struct wl_proxy *p, uint32_t scale)
{
   struct wrap *w = data;

   pthread_mutex_lock(&lock);
   if (scale)
      x.scale = scale / 120.0;
   pthread_mutex_unlock(&lock);
   GAME(w, 0, void (*)(void *, struct wl_proxy *, uint32_t))(w->data, p, scale);
}

static const listener_fn fractional[] = { (listener_fn)preferred_scale };

/* What this one has of each: its listener, and how new a proxy it knows all of. */
static const struct
{
   const char *name;
   const listener_fn *listener;
   uint32_t version;
} kinds[] = { [KEYBOARD] = { "wl_keyboard", keyboard, 10 },
   [POINTER] = { "wl_pointer", pointer, 10 }, [SCALE] = { "wp_fractional_scale_v1", fractional, 1 } };

/* A library's own function: after this one where it's the game's, else the one
 * that's loaded (by a library loaded for itself, as Qt's plugins, where RTLD_NEXT
 * doesn't see it). */
static void *own(const char *library, const char *name)
{
   void *f = dlsym(RTLD_NEXT, name), *lib;

   if (!f && (lib = dlopen(library, RTLD_NOW | RTLD_NOLOAD)))
   {
      f = dlsym(lib, name);
      dlclose(lib);
   }
   return f;
}

static void *wayland(const char *name)
{
   return own("libwayland-client.so.0", name);
}

static bool resolve(void)
{
   static bool done;

   if (!done)
   {
      real_add_listener = wayland("wl_proxy_add_listener");
      real_get_listener = wayland("wl_proxy_get_listener");
      real_get_user_data = wayland("wl_proxy_get_user_data");
      real_set_user_data = wayland("wl_proxy_set_user_data");
      real_destroy = wayland("wl_proxy_destroy");
      real_get_class = wayland("wl_proxy_get_class");
      real_get_version = wayland("wl_proxy_get_version");
      done = real_add_listener && real_get_listener && real_get_user_data && real_set_user_data
         && real_destroy && real_get_class && real_get_version;
   }
   return done;
}

/* Its wrap while it's still this one's (a proxy's memory is used again once it's
 * destroyed, which isn't always by wl_proxy_destroy). Locked. */
static struct wrap *wrap_of(struct wl_proxy *proxy)
{
   int i;

   for (i = 0; i < WRAPS; i++)
      if (wraps[i].proxy == proxy)
      {
         if (real_get_listener(proxy) == (const void *)kinds[wraps[i].kind].listener)
            return &wraps[i];
         wraps[i].proxy = NULL;
      }
   return NULL;
}

/* ---- libwayland-client's functions ---------------------------------------- */

HOOK int wl_proxy_add_listener(struct wl_proxy *proxy, const listener_fn *listener, void *data)
{
   struct wrap *w = NULL;
   const char *name;
   int i, k = -1, r;

   if (!resolve())
      return -1;
   /* Only where Steam's overlay is. */
   if (proxy && listener && steams("XCheckIfEvent") && (name = real_get_class(proxy)))
      for (i = 0; i < (int)(sizeof(kinds) / sizeof(*kinds)); i++)
         if (strcmp(name, kinds[i].name) == 0 && real_get_version(proxy) <= kinds[i].version)
            k = i;
   if (k < 0)
      return real_add_listener(proxy, listener, data);
   pthread_mutex_lock(&lock);
   wrap_of(proxy);
   /* Not one whose proxy may be gone: its memory isn't to be looked at. */
   for (i = 0; i < WRAPS && !w; i++)
      if (!wraps[i].proxy)
         w = &wraps[i];
   if (w)
   {
      w->proxy = proxy;
      w->kind = (enum kind)k;
      w->listener = listener;
      w->data = data;
   }
   pthread_mutex_unlock(&lock);
   if (!w)
      return real_add_listener(proxy, listener, data);
   if ((r = real_add_listener(proxy, kinds[k].listener, w)) != 0)
   {
      pthread_mutex_lock(&lock);
      w->proxy = NULL;
      pthread_mutex_unlock(&lock);
   }
   return r;
}

HOOK const void *wl_proxy_get_listener(struct wl_proxy *proxy)
{
   struct wrap *w;
   const void *r;

   if (!resolve())
      return NULL;
   pthread_mutex_lock(&lock);
   r = (w = wrap_of(proxy)) ? (const void *)w->listener : real_get_listener(proxy);
   pthread_mutex_unlock(&lock);
   return r;
}

HOOK void *wl_proxy_get_user_data(struct wl_proxy *proxy)
{
   struct wrap *w;
   void *r;

   if (!resolve())
      return NULL;
   pthread_mutex_lock(&lock);
   r = (w = wrap_of(proxy)) ? w->data : real_get_user_data(proxy);
   pthread_mutex_unlock(&lock);
   return r;
}

HOOK void wl_proxy_set_user_data(struct wl_proxy *proxy, void *data)
{
   struct wrap *w;

   if (!resolve())
      return;
   pthread_mutex_lock(&lock);
   if ((w = wrap_of(proxy)))
      w->data = data;
   else
      real_set_user_data(proxy, data);
   pthread_mutex_unlock(&lock);
}

HOOK void wl_proxy_destroy(struct wl_proxy *proxy)
{
   struct wrap *w;

   if (!resolve())
      return;
   pthread_mutex_lock(&lock);
   if ((w = wrap_of(proxy)))
      w->proxy = NULL;
   pthread_mutex_unlock(&lock);
   real_destroy(proxy);
}

/* ---- X11 by xcb ------------------------------------------------------------ */

/* Steam's overlay draws on an X window only if it saw it made by Xlib; a window
 * made by xcb (Qt's) it never knows, and draws nothing. Told it's a window of
 * the kind it needs to know nothing of (as Wayland's), it draws. Steam's Vulkan
 * layer tells it the window's kind by the first VulkanSteamOverlaySetWindowType
 * there is: this one's, where it's before Steam's (LD_PRELOAD). */
#define XCB_WINDOWS 256

typedef struct
{
   unsigned int sequence;
} xcb_cookie;

static uint32_t xcb_windows[XCB_WINDOWS];
static int xcb_next;

static void made_by_xcb(uint32_t window)
{
   int i;

   pthread_mutex_lock(&lock);
   for (i = 0; i < XCB_WINDOWS && xcb_windows[i] != window; i++)
      ;
   if (i == XCB_WINDOWS)
      xcb_windows[xcb_next++ % XCB_WINDOWS] = window;
   pthread_mutex_unlock(&lock);
}

static bool by_xcb(uint32_t window)
{
   bool r = false;
   int i;

   pthread_mutex_lock(&lock);
   for (i = 0; i < XCB_WINDOWS && !r; i++)
      r = window && xcb_windows[i] == window;
   pthread_mutex_unlock(&lock);
   return r;
}

HOOK xcb_cookie xcb_create_window(void *c, uint8_t depth, uint32_t wid, uint32_t parent, int16_t x,
      int16_t y, uint16_t width, uint16_t height, uint16_t border, uint16_t class, uint32_t visual,
      uint32_t mask, const void *values)
{
   static xcb_cookie (*next)(void *, uint8_t, uint32_t, uint32_t, int16_t, int16_t, uint16_t,
         uint16_t, uint16_t, uint16_t, uint32_t, uint32_t, const void *);

   if (!next)
      next = (xcb_cookie (*)(void *, uint8_t, uint32_t, uint32_t, int16_t, int16_t, uint16_t,
            uint16_t, uint16_t, uint16_t, uint32_t, uint32_t, const void *))own("libxcb.so.1",
            "xcb_create_window");
   made_by_xcb(wid);
   return next(c, depth, wid, parent, x, y, width, height, border, class, visual, mask, values);
}

HOOK xcb_cookie xcb_map_window(void *connection, uint32_t window)
{
   static xcb_cookie (*next)(void *, uint32_t);

   if (!next)
      next = (xcb_cookie (*)(void *, uint32_t))own("libxcb.so.1", "xcb_map_window");
   made_by_xcb(window);
   return next(connection, window);
}

/* The game's events as xcb gives them: its keys (core events) and mouse (XInput
 * 2, as Qt's), shown to the overlay; what it takes, the game isn't given. Not
 * Xlib's (its games' Steam sees), nor before a window was told of as above. */
static bool xcb_game;
/* Whether one of its windows has the focus, known before a window was told of too:
 * it mostly has it by then, and isn't told again. Without it the overlay opens, but
 * Steam leaves the controller to the game. */
static bool xcb_focused;

static uint32_t u32(const uint8_t *p, int at)
{
   uint32_t v;

   memcpy(&v, p + at, sizeof(v));
   return v;
}

static uint16_t u16(const uint8_t *p, int at)
{
   uint16_t v;

   memcpy(&v, p + at, sizeof(v));
   return v;
}

static bool by_xlib(void *caller)
{
   Dl_info info;

   return dladdr(caller, &info) && info.dli_fname && strstr(info.dli_fname, "libX11");
}

/* The cursor the game last gave each of its windows (by xcb), and whether the
 * usual one is shown there instead while the overlay is open: Steam does so for
 * Xlib's games, but sees nothing of xcb's, and a game hiding its cursor when the
 * mouse doesn't move (it doesn't, for the game, while the overlay's open) would
 * hide the overlay's too. */
#define CURSORS 64
#define CW_CURSOR 0x4000

static struct
{
   uint32_t window, cursor;
   bool known, held;
} cursors[CURSORS];
static int cursor_next;
static void *cursor_connection;
static bool overlay_open;
static xcb_cookie (*real_change)(void *, uint32_t, uint32_t, const void *);
static int (*real_xcb_flush)(void *);

/* Locked. */
static int cursor_of(uint32_t window)
{
   int i;

   for (i = 0; i < CURSORS; i++)
      if (cursors[i].window == window)
         return i;
   i = cursor_next++ % CURSORS;
   memset(&cursors[i], 0, sizeof(cursors[i]));
   cursors[i].window = window;
   return i;
}

/* What the mouse's moving tells: whether the overlay is open (it takes the
 * moves then). window: the one it's over. Locked. */
static void overlay_shown(bool open, uint32_t window)
{
   int i;

   /* The window it's over, and those the game gave a cursor of its own (one
    * they're in has theirs). */
   if (open && window && !cursors[i = cursor_of(window)].held)
   {
      cursors[i].held = true;
      x.define_cursor(x.display, window, None);
   }
   for (i = 0; open && !overlay_open && i < CURSORS; i++)
      if (cursors[i].window && cursors[i].known && cursors[i].cursor && !cursors[i].held)
      {
         cursors[i].held = true;
         x.define_cursor(x.display, cursors[i].window, None);
      }
   if (open)
      XFlush(x.display);
   if (!open && overlay_open)
   {
      if (!real_change)
         real_change = (xcb_cookie (*)(void *, uint32_t, uint32_t, const void *))own("libxcb.so.1",
               "xcb_change_window_attributes");
      if (!real_xcb_flush)
         real_xcb_flush = (int (*)(void *))own("libxcb.so.1", "xcb_flush");
      for (i = 0; i < CURSORS; i++)
         if (cursors[i].held)
         {
            cursors[i].held = false;
            if (cursors[i].known && cursor_connection && real_change)
               real_change(cursor_connection, cursors[i].window, CW_CURSOR, &cursors[i].cursor);
         }
      if (cursor_connection && real_xcb_flush)
         real_xcb_flush(cursor_connection);
   }
   overlay_open = open;
}

HOOK xcb_cookie xcb_change_window_attributes(void *c, uint32_t window, uint32_t mask,
      const void *list)
{
   const uint32_t *values = list;
   uint32_t rest[32];
   xcb_cookie none = { 0 };
   bool held = false;
   int at, i, n;

   if (!real_change)
      real_change = (xcb_cookie (*)(void *, uint32_t, uint32_t, const void *))own("libxcb.so.1",
            "xcb_change_window_attributes");
   if (mask & CW_CURSOR)
   {
      /* Values are in the order of their bits. */
      at = __builtin_popcount(mask & (CW_CURSOR - 1));
      pthread_mutex_lock(&lock);
      i = cursor_of(window);
      cursors[i].cursor = values[at];
      cursors[i].known = true;
      cursor_connection = c;
      /* While the overlay's open, none of the game's. */
      held = cursors[i].held = cursors[i].held || overlay_open;
      pthread_mutex_unlock(&lock);
      if (held)
      {
         n = __builtin_popcount(mask);
         for (i = 0; i < n && i < 32; i++)
            if (i != at)
               rest[i < at ? i : i - 1] = values[i];
         if (!(mask &= ~(uint32_t)CW_CURSOR))
            return none;
         list = rest;
      }
   }
   return real_change(c, window, mask, list);
}

/* True if the overlay took it. */
static bool taken_xcb(const uint8_t *e)
{
   static int xinput = -1;
   int type = e[0] & 0x7f, b, op, ev, err;
   bool taken = false;

   pthread_mutex_lock(&lock);
   if (type == FocusIn || type == FocusOut)
      xcb_focused = type == FocusIn;
   if (!xcb_game || !start_x())
   {
      pthread_mutex_unlock(&lock);
      return false;
   }
   if (xinput < 0)
      xinput = XQueryExtension(x.display, "XInputExtension", &op, &ev, &err) ? op : 0;
   switch (type)
   {
   case KeyPress:
   case KeyRelease:
      /* detail: keycode; state at 28. */
      x.state_mask = u16(e, 28) & 0xff;
      taken = input(type, u32(e, 4), e[1]);
      /* Its key opens it: the cursor's to be seen before the mouse moves. */
      if (type == KeyPress)
         overlay_shown(taken, 0);
      /* A release always: the game mustn't think a key is held. */
      taken = taken && type == KeyPress;
      break;
   case FocusIn:
   case FocusOut:
      focus(type == FocusIn, false);
      break;
   case GenericEvent:
      /* XInput 2's: event type at 8, time 12, detail 16, event_x/y 44/48
       * (16.16), effective modifiers 76. */
      if (!xinput || e[1] != xinput)
         break;
      switch (u16(e, 8))
      {
      case 4: /* XI_ButtonPress */
      case 5: /* XI_ButtonRelease */
      case 6: /* XI_Motion */
         x.x = (int)u32(e, 44) >> 16;
         x.y = (int)u32(e, 48) >> 16;
         x.state_mask = u32(e, 76) & 0xff;
         b = (int)u32(e, 16);
         if (u16(e, 8) == 6)
         {
            taken = input(MotionNotify, u32(e, 12), 0);
            /* event: the window it's over, at 24. */
            overlay_shown(taken, u32(e, 24));
         }
         else
         {
            bool down = u16(e, 8) == 4;
            taken = input(down ? ButtonPress : ButtonRelease, u32(e, 12), (unsigned)b) && down;
            if (b >= 1 && b <= 3)
            {
               unsigned bit = Button1Mask << (b - 1);
               x.buttons = down ? x.buttons | bit : x.buttons & ~bit;
            }
         }
         break;
      }
      break;
   }
   pthread_mutex_unlock(&lock);
   return taken;
}

static void *(*xcb_own(const char *name))(void *)
{
   return (void *(*)(void *))own("libxcb.so.1", name);
}

#define XCB_EVENT_HOOK(name) \
   HOOK void *name(void *c) \
   { \
      static void *(*next)(void *); \
      void *e; \
      bool xlib = by_xlib(__builtin_return_address(0)); \
      if (!next) \
         next = xcb_own(#name); \
      while ((e = next(c)) && !xlib && taken_xcb(e)) \
         free(e); \
      return e; \
   }
XCB_EVENT_HOOK(xcb_wait_for_event)
XCB_EVENT_HOOK(xcb_poll_for_event)
XCB_EVENT_HOOK(xcb_poll_for_queued_event)

/* The focus it had before, told again for a while: the overlay takes some seconds to
 * start, and what it's told before that may be lost. */
static void *tell_focus(void *unused)
{
   int i;

   (void)unused;
   for (i = 0; i < 10; i++)
   {
      pthread_mutex_lock(&lock);
      if (xcb_focused && start_x())
      {
         x.focused = false;
         focus(true, false);
      }
      pthread_mutex_unlock(&lock);
      sleep(1);
   }
   return NULL;
}

HOOK void VulkanSteamOverlaySetWindowType(uintptr_t window, int type)
{
   set_window_type_fn steam = (set_window_type_fn)steams("VulkanSteamOverlaySetWindowType");
   bool first = false;
   pthread_t thread;

   if (type == 2 && by_xcb((uint32_t)window))
   {
      type = 3;
      pthread_mutex_lock(&lock);
      first = !xcb_game;
      xcb_game = true;
      pthread_mutex_unlock(&lock);
   }
   if (steam)
      steam(window, type);
   if (first && pthread_create(&thread, NULL, tell_focus, NULL) == 0)
      pthread_detach(thread);
}

/* ---- Controllers --------------------------------------------------------- */

/* Steam's open remembers what's a controller, and its read gives the game nothing
 * of them while the overlay is open. A game built for big files calls open64
 * instead (the same here), which Steam doesn't have: told of it as by open. */
static int open_input(const char *name, const char *path, int flags, mode_t mode)
{
   typedef int (*open_fn)(const char *, int, ...);
   open_fn f = NULL;

   if (strncmp(path, "/dev/input/event", 16) == 0)
      f = (open_fn)steams("open");
   if (!f)
      f = (open_fn)dlsym(RTLD_NEXT, name);
   if (!f)
   {
      errno = ENOSYS;
      return -1;
   }
   return f(path, flags, mode);
}

HOOK int open64(const char *path, int flags, ...)
{
   mode_t mode = 0;
   va_list args;

   if (__OPEN_NEEDS_MODE(flags))
   {
      va_start(args, flags);
      mode = va_arg(args, mode_t);
      va_end(args);
   }
   return open_input("open64", path, flags, mode);
}

/* ---- In a Flatpak ------------------------------------------------------------ */

/* A Flatpak has a pid namespace of its own: the overlay turns its link to Steam
 * off when it isn't in Steam's, and names its channels to Steam by its pid as
 * Steam knows it. So to the overlay, and only to it: Steam's namespace
 * (FUSEBOX_HOST_PIDNS, as /proc/self/ns/pid reads there), the pid outside, and Steam running though the sandbox
 * can't see it. The pid outside FuseBox tells, at FUSEBOX_PID_SOCKET: what
 * connects to it the kernel tells it the pid of, as it is there. Nothing where
 * these aren't set. */
static bool by_overlay(void *caller)
{
   Dl_info info;

   return dladdr(caller, &info) && info.dli_fname && strstr(info.dli_fname, "gameoverlayrenderer");
}

static pid_t outside_pid(pid_t me)
{
   static pid_t inside, outside;
   const char *path = getenv("FUSEBOX_PID_SOCKET");
   struct sockaddr_un a;
   char text[16];
   ssize_t n;
   int s;

   if (inside == me && outside)
      return outside;
   if (!path || !path[0] || strlen(path) >= sizeof(a.sun_path)
         || (s = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
      return me;
   memset(&a, 0, sizeof(a));
   a.sun_family = AF_UNIX;
   strcpy(a.sun_path, path);
   n = connect(s, (struct sockaddr *)&a, sizeof(a)) == 0 ? read(s, text, sizeof(text) - 1) : -1;
   close(s);
   if (n <= 0)
      return me;
   text[n] = '\0';
   inside = me;
   outside = (pid_t)atol(text);
   return outside > 0 ? outside : me;
}
HOOK pid_t getpid(void)
{
   pid_t me = (pid_t)syscall(SYS_getpid);

   return by_overlay(__builtin_return_address(0)) ? outside_pid(me) : me;
}

/* Its namespace it knows by the inode of /proc/self/ns/pid (glibc's old stat,
 * which it calls); Steam's is "pid:[<inode>]". */
static int namespace_stat(const char *version, int ver, const char *path, struct stat *buf,
      void *caller)
{
   int (*next)(int, const char *, struct stat *) = (int (*)(int, const char *, struct stat *))dlvsym(
         RTLD_NEXT, version, "GLIBC_2.2.5");
   const char *ns = getenv("FUSEBOX_HOST_PIDNS"), *at;
   int r;

   if (!next)
   {
      errno = ENOSYS;
      return -1;
   }
   r = next(ver, path, buf);
   if (r == 0 && ns && (at = strchr(ns, '[')) && strcmp(path, "/proc/self/ns/pid") == 0
         && by_overlay(caller))
      buf->st_ino = (ino_t)strtoull(at + 1, NULL, 10);
   return r;
}

HOOK int __xstat(int ver, const char *path, struct stat *buf)
{
   return namespace_stat("__xstat", ver, path, buf, __builtin_return_address(0));
}

HOOK int __xstat64(int ver, const char *path, struct stat *buf)
{
   return namespace_stat("__xstat64", ver, path, buf, __builtin_return_address(0));
}

HOOK int kill(pid_t pid, int sig)
{
   static int (*next)(pid_t, int);
   int r;

   if (!next)
      next = (int (*)(pid_t, int))dlsym(RTLD_NEXT, "kill");
   r = next(pid, sig);
   /* Steam's pid is outside: whether it runs, the sandbox can't say. */
   if (r < 0 && errno == ESRCH && sig == 0 && pid > 0 && getenv("FUSEBOX_PID_SOCKET")
         && by_overlay(__builtin_return_address(0)))
   {
      errno = 0;
      return 0;
   }
   return r;
}
