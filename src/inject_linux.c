#ifndef _WIN32

#define _GNU_SOURCE
#include "inject.h"
#include "platform.h"

#include <SDL3/SDL.h>
#include <fcntl.h>
#include <poll.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>

#define GAMES 8
/* How often it's looked whether it's over (ms). */
#define LOOK_MS 200

static struct lanhook *map_memory(Uint32 pid, bool make)
{
   char name[64];
   struct stat st;
   void *map = MAP_FAILED;
   int fd;

   SDL_snprintf(name, sizeof(name), LANHOOK_MEMORY, (unsigned)pid);
   /* One with that number that didn't get to end. */
   if (make)
      shm_unlink(name);
   if ((fd = shm_open(name, O_RDWR | O_CLOEXEC | (make ? O_CREAT | O_EXCL : 0), 0600)) < 0)
      return NULL;
   if ((!make || ftruncate(fd, sizeof(struct lanhook)) == 0) && fstat(fd, &st) == 0
         && st.st_uid == getuid() && st.st_size >= (off_t)sizeof(struct lanhook))
      map = mmap(NULL, sizeof(struct lanhook), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
   close(fd);
   return map == MAP_FAILED ? NULL : map;
}

/* ---- Where the game is started -------------------------------------------- */

/* A library's path (lib/<name>), as LD_PRELOAD can have it: without spaces and
 * colons. */
static bool library(const char *name, char *dst, size_t size)
{
   const char *run = SDL_getenv("XDG_RUNTIME_DIR");
   char real[1100];

   SDL_snprintf(real, sizeof(real), "%slib/%s", SDL_GetBasePath(), name);
   if (!platform_exists(real))
      return false;
   SDL_strlcpy(dst, real, size);
   if (!SDL_strpbrk(real, " :"))
      return true;
   /* By a link, where only the user can write. */
   if (!run || !run[0] || SDL_strpbrk(run, " :"))
      return false;
   SDL_snprintf(dst, size, "%s/%s", run, name);
   unlink(dst);
   return symlink(real, dst) == 0;
}

/* After what's there, as Steam's overlay. */
static void preload(const char *path)
{
   char list[4096];
   const char *had = getenv("LD_PRELOAD");

   SDL_snprintf(list, sizeof(list), "%s%s%s", had ? had : "", had && had[0] ? ":" : "", path);
   setenv("LD_PRELOAD", list, 1);
}

bool inject_prepare(void)
{
   char path[1200], pid[16];
   struct lanhook *shared;

   if (!library(LANHOOK_LIBRARY, path, sizeof(path))
         || !(shared = map_memory((Uint32)getpid(), true)))
      return false;
   shared->version = LANHOOK_VERSION;
   munmap(shared, sizeof(*shared));
   SDL_snprintf(pid, sizeof(pid), "%u", (unsigned)getpid());
   setenv(LANHOOK_ENV, pid, 1);
   preload(path);
   return true;
}

void inject_overlay(void)
{
   const char *had = getenv("LD_PRELOAD");
   char path[1200], list[4096];

   /* Before Steam's: Steam's Vulkan layer is to find its functions first. */
   if (had && SDL_strstr(had, "gameoverlayrenderer")
         && library("libfuseboxoverlay.so", path, sizeof(path)))
   {
      SDL_snprintf(list, sizeof(list), "%s:%s", path, had);
      setenv("LD_PRELOAD", list, 1);
   }
}

void inject_over(void)
{
   char name[64];

   SDL_snprintf(name, sizeof(name), LANHOOK_MEMORY, (unsigned)getpid());
   shm_unlink(name);
}

/* ---- A Flatpak's game -------------------------------------------------------- */

/* Steam's overlay in a Flatpak (overlayhook_linux.c): the libraries and Steam's
 * Vulkan layer seen there, Steam's shared memory and X11, and the pids the
 * overlay asks for told, as they are out here. */
static struct
{
   int fd;
   SDL_Thread *thread;
   SDL_AtomicInt stop;
   char path[108];
} pids = { -1, NULL, { 0 }, "" };

/* What connects is told its pid as it is here: the kernel's, by its socket. */
static int answer_pids(void *unused)
{
   while (!SDL_GetAtomicInt(&pids.stop))
   {
      struct pollfd p = { pids.fd, POLLIN, 0 };
      struct ucred who;
      socklen_t n = sizeof(who);
      char text[16];
      int c;

      if (poll(&p, 1, LOOK_MS) <= 0 || (c = accept4(pids.fd, NULL, NULL, SOCK_CLOEXEC)) < 0)
         continue;
      if (getsockopt(c, SOL_SOCKET, SO_PEERCRED, &who, &n) == 0)
         (void)!write(c, text, (size_t)SDL_snprintf(text, sizeof(text), "%d", (int)who.pid));
      close(c);
   }
   return 0;
}

static bool start_pids(void)
{
   struct sockaddr_un a;

   SDL_zero(a);
   a.sun_family = AF_UNIX;
   SDL_snprintf(pids.path, sizeof(pids.path), "/tmp/fusebox-pid-%u.sock", (unsigned)getpid());
   SDL_strlcpy(a.sun_path, pids.path, sizeof(a.sun_path));
   unlink(pids.path);
   if ((pids.fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) < 0)
      return false;
   if (bind(pids.fd, (struct sockaddr *)&a, sizeof(a)) != 0 || chmod(pids.path, 0600) != 0
         || listen(pids.fd, 16) != 0
         || !(pids.thread = SDL_CreateThread(answer_pids, "flatpak pids", NULL)))
   {
      close(pids.fd);
      pids.fd = -1;
      unlink(pids.path);
      return false;
   }
   return true;
}

/* An argument for sh, quoted. */
static void quoted(char *dst, size_t size, const char *s)
{
   size_t n = SDL_strlen(dst);

   n += (size_t)SDL_snprintf(dst + n, size > n ? size - n : 0, " '");
   for (; *s && n + 5 < size; s++)
      n += (size_t)SDL_snprintf(dst + n, size - n, *s == '\'' ? "'\\''" : "%c", *s);
   SDL_snprintf(dst + n, size > n ? size - n : 0, "'");
}

static void option(char *dst, size_t size, const char *name, const char *value)
{
   char arg[2048];

   SDL_snprintf(arg, sizeof(arg), "%s%s", name, value);
   quoted(dst, size, arg);
}

/* A folder seen there as it is here. */
static void see(char *dst, size_t size, const char *path, int up)
{
   char dir[1100], *slash;

   SDL_strlcpy(dir, path, sizeof(dir));
   while (up-- > 0 && (slash = SDL_strrchr(dir, '/')) && slash > dir)
      *slash = '\0';
   SDL_strlcat(dir, ":ro", sizeof(dir));
   option(dst, size, "--filesystem=", dir);
}

bool inject_flatpak(char *exe, size_t exe_size, char *args, size_t args_size)
{
   static const char *const steams[] = { "SteamGameId", "SteamOverlayGameId", "SteamAppId" };
   const char *had = getenv("LD_PRELOAD"), *bin = SDL_strstr(exe, "/flatpak/exports/bin/");
   const char *data = SDL_getenv("XDG_DATA_HOME"), *home = SDL_getenv("HOME"), *v;
   char run[4096], inside[2048], item[1100], layers[1100], ns[128], *list, *p, *save;
   ssize_t n;
   size_t i;

   if (!bin || !had || !SDL_strstr(had, "gameoverlayrenderer")
         || (n = readlink("/proc/self/ns/pid", ns, sizeof(ns) - 1)) <= 0 || !start_pids())
      return false;
   ns[n] = '\0';
   SDL_strlcpy(run, "run --device=shm --socket=x11 --filesystem=/tmp", sizeof(run));
   /* Of what's preloaded, Steam's overlay and this one's (not the LAN's). */
   inside[0] = '\0';
   list = SDL_strdup(had);
   for (p = SDL_strtok_r(list, ": ", &save); p; p = SDL_strtok_r(NULL, ": ", &save))
      if (SDL_strstr(p, "gameoverlayrenderer") || SDL_strstr(p, "fuseboxoverlay"))
      {
         SDL_strlcat(inside, inside[0] ? ":" : "", sizeof(inside));
         SDL_strlcat(inside, p, sizeof(inside));
         /* Steam's whole folder: the overlay's are beside its library. */
         see(run, sizeof(run), p, SDL_strstr(p, "gameoverlayrenderer") ? 2 : 1);
      }
   SDL_free(list);
   option(run, sizeof(run), "--env=LD_PRELOAD=", inside);
   option(run, sizeof(run), "--env=FUSEBOX_PID_SOCKET=", pids.path);
   option(run, sizeof(run), "--env=FUSEBOX_HOST_PIDNS=", ns);
   option(run, sizeof(run), "--env=ENABLE_VK_LAYER_VALVE_steam_overlay_1=", "1");
   /* Where Steam puts its Vulkan layer's manifest. */
   if (data && data[0])
      SDL_snprintf(layers, sizeof(layers), "%s/vulkan/implicit_layer.d", data);
   else
      SDL_snprintf(layers, sizeof(layers), "%s/.local/share/vulkan/implicit_layer.d",
            home ? home : "");
   if (platform_exists(layers))
   {
      option(run, sizeof(run), "--env=VK_ADD_IMPLICIT_LAYER_PATH=", layers);
      see(run, sizeof(run), layers, 0);
   }
   for (i = 0; i < SDL_arraysize(steams); i++)
      if ((v = getenv(steams[i])))
      {
         SDL_snprintf(item, sizeof(item), "--env=%s=", steams[i]);
         option(run, sizeof(run), item, v);
      }
   quoted(run, sizeof(run), bin + SDL_strlen("/flatpak/exports/bin/"));
   SDL_strlcat(run, " ", sizeof(run));
   SDL_strlcat(run, args, sizeof(run));
   if (SDL_strlen(run) + 1 >= sizeof(run) || SDL_strlen(run) + 1 > args_size)
   {
      inject_flatpak_over();
      return false;
   }
   SDL_strlcpy(args, run, args_size);
   SDL_strlcpy(exe, "flatpak", exe_size);
   return true;
}

void inject_flatpak_over(void)
{
   if (!pids.thread)
      return;
   SDL_SetAtomicInt(&pids.stop, 1);
   SDL_WaitThread(pids.thread, NULL);
   pids.thread = NULL;
   SDL_SetAtomicInt(&pids.stop, 0);
   close(pids.fd);
   pids.fd = -1;
   unlink(pids.path);
}

/* ---- The session ---------------------------------------------------------- */

/* A game: by the FuseBox that runs it. */
struct game
{
   Uint32 pid;
   struct lanhook *shared;
   int s;
   SDL_Thread *thread;
   SDL_AtomicInt over;
};

static struct
{
   SDL_Mutex *lock;
   struct vlan *v;
   Uint32 net, players;
   int me;
   struct game *games[GAMES];
   int count;
} in;

static void init(void)
{
   if (!in.lock)
      in.lock = SDL_CreateMutex();
}

static void set(int32_t *value, int32_t v)
{
   __atomic_store_n(value, v, __ATOMIC_RELEASE);
}

static void answer_one(int s)
{
   struct timeval tv = { 0, 500000 };
   struct lanhook_ask q;
   struct ucred who;
   socklen_t len = sizeof(who);
   Uint8 ok = 0;

   setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
   if (getsockopt(s, SOL_SOCKET, SO_PEERCRED, &who, &len) == 0 && who.uid == getuid()
         && recv(s, &q, sizeof(q), 0) == sizeof(q))
   {
      SDL_LockMutex(in.lock);
      ok = in.v && vlan_open(in.v, q.player, q.port, q.udp != 0);
      SDL_UnlockMutex(in.lock);
      send(s, &ok, 1, MSG_NOSIGNAL);
   }
   close(s);
}

/* Answers what's in the game. */
static int SDLCALL answer(void *user)
{
   struct game *g = user;

   while (!SDL_GetAtomicInt(&g->over))
   {
      struct pollfd p = { g->s, POLLIN, 0 };
      int s;

      if (poll(&p, 1, LOOK_MS) > 0 && (s = accept4(g->s, NULL, NULL, SOCK_CLOEXEC)) >= 0)
         answer_one(s);
   }
   return 0;
}

static void inform(struct game *g)
{
   set(&g->shared->net, (int32_t)in.net);
   set(&g->shared->me, in.me);
   set(&g->shared->players, (int32_t)in.players);
   set(&g->shared->change, g->shared->change + 1);
   set(&g->shared->active, in.v != NULL);
}

void inject_lan(struct vlan *v, Uint32 net, int me, Uint32 players)
{
   int i;

   init();
   SDL_LockMutex(in.lock);
   in.v = v;
   in.net = net;
   in.me = me;
   in.players = players;
   for (i = 0; i < in.count; i++)
      inform(in.games[i]);
   SDL_UnlockMutex(in.lock);
}

static void drop(struct game *g)
{
   SDL_SetAtomicInt(&g->over, 1);
   if (g->thread)
      SDL_WaitThread(g->thread, NULL);
   if (g->s >= 0)
      close(g->s);
   if (g->shared)
   {
      set(&g->shared->active, 0);
      munmap(g->shared, sizeof(*g->shared));
   }
   SDL_free(g);
}

static int listener(Uint32 pid)
{
   struct sockaddr_un a;
   int s = socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0);
   int n;

   SDL_zero(a);
   a.sun_family = AF_UNIX;
   n = SDL_snprintf(a.sun_path + 1, sizeof(a.sun_path) - 1, LANHOOK_SOCKET, (unsigned)pid);
   if (s >= 0 && (bind(s, (struct sockaddr *)&a, (socklen_t)(offsetof(struct sockaddr_un, sun_path) + 1 + (size_t)n)) != 0
            || listen(s, 64) != 0))
   {
      close(s);
      s = -1;
   }
   return s;
}

static bool join(Uint32 pid)
{
   struct game *g;
   int i;

   init();
   for (i = 0; i < in.count; i++)
      if (in.games[i]->pid == pid)
         return true;
   if (in.count >= GAMES || !(g = SDL_calloc(1, sizeof(*g))))
      return false;
   g->pid = pid;
   g->s = -1;
   if (!(g->shared = map_memory(pid, false)) || g->shared->version != LANHOOK_VERSION
         || (g->s = listener(pid)) < 0 || !(g->thread = SDL_CreateThread(answer, "lan", g)))
   {
      drop(g);
      return false;
   }
   SDL_LockMutex(in.lock);
   inform(g);
   in.games[in.count++] = g;
   SDL_UnlockMutex(in.lock);
   return true;
}

/* Whether the process has the library: not one that's linked statically, 32-bit, or
 * in a sandbox. */
static bool has_library(Uint32 pid)
{
   char path[64], line[2048];
   bool found = false;
   FILE *f;

   SDL_snprintf(path, sizeof(path), "/proc/%u/maps", (unsigned)pid);
   if (!(f = fopen(path, "re")))
      return false;
   while (!found && fgets(line, sizeof(line), f))
      found = SDL_strstr(line, "/" LANHOOK_LIBRARY) != NULL;
   fclose(f);
   return found;
}

bool inject_into(Uint32 game, Uint32 pid)
{
   return join(game) && has_library(pid);
}

bool inject_ready(Uint32 pid)
{
   return has_library(pid);
}

void inject_end(void)
{
   if (!in.lock)
      return;
   inject_lan(NULL, 0, 0, 0);
   while (in.count)
      drop(in.games[--in.count]);
}

#endif
