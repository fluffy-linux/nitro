/* nitro - a tiny but flexible init system and process supervisior */
/* SPDX-License-Identifier: 0BSD */

/* for pipe2, dup3 on glibc even if they are in POSIX.1-2024. */
#define _GNU_SOURCE

#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#ifdef __linux__
#include <sys/mman.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/vfs.h>
#include <sched.h>
#define CGROUP2_SUPER_MAGIC 0x63677270  /* linux/magic.h */
#endif
#ifdef __NetBSD__
#include <sys/mount.h>
#include <sys/reboot.h>
#include <fs/tmpfs/tmpfs_args.h>
#include <ufs/ufs/ufsmount.h>
#endif
#ifdef __FreeBSD__
#include <sys/mount.h>
#include <sys/uio.h>
#include <sys/reboot.h>
#define IOV_STR(s) { .iov_base = (void *)s, .iov_len = sizeof (s) }
#endif

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <glob.h>
#include <limits.h>
#include <paths.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <syslog.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#include "nitro.h"

#define DELAY_SPAWN_ERROR 2000   /* ms to wait when fork failed */
#define DELAY_STARTING 2000      /* ms until s service is considered up */
#define DELAY_RESPAWN 1000       /* ms to wait if a serviced crashed when starting */
#define TIMEOUT_SHUTDOWN 7000    /* ms before killing a service */
#define TIMEOUT_FINISH 7000      /* ms before killing the service finish script */
#define TIMEOUT_SIGTERM 7000     /* max wait after SIGTERM */
#define TIMEOUT_SIGKILL 7000     /* max wait after SIGKILL */
#define TIMEOUT_SYS_FINISH 30000 /* ms before killing SYS/finish */
#define TIMEOUT_SYS_FINAL 30000  /* ms before killing SYS/final */

/* no stdio */
#ifdef DEBUG
#define assert(x)                                                           \
	do { if (!(x)) { prn(2, "%s:%d: %s: error: assertion failed: %s\n", \
	     __FILE__, __LINE__, __func__, #x); abort(); } } while (0)
#else
#define assert(x) do { if (!(x)) abort(); } while (0)
#endif

extern char **environ;
char **child_environ;
#define ENVSIZE 64
char *envbuf[ENVSIZE+1];

typedef int64_t deadline;               /* milliseconds since boot */

deadline
time_now()
{
	struct timespec now;

	/* prefer a clock that does *not* count time during suspend, as we
	   are measuring delays */
#if defined(CLOCK_UPTIME)
	clock_gettime(CLOCK_UPTIME, &now);
#elif defined(CLOCK_UPTIME_RAW)
	clock_gettime(CLOCK_UPTIME_RAW, &now);
#else
	clock_gettime(CLOCK_MONOTONIC, &now);
#endif

	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

enum global_state {
	GLBL_UP = 0,
	GLBL_WAIT_FINISH,
	GLBL_SHUTDOWN,
	GLBL_WAIT_TERM,
	GLBL_WAIT_KILL,
	GLBL_FINAL,
} global_state;

enum process_events {
	EVNT_TIMEOUT = 1,
	EVNT_WANT_UP,
	EVNT_WANT_DOWN,
	EVNT_WANT_RESTART,
	EVNT_SETUP,             /* setup script exited */
	EVNT_EXITED,
	EVNT_FINISHED,          /* finish script exited */
};

struct service {
	char name[64];
	char dir[PATH_MAX];     /* its directory, for name@x that of name@ */
	int dirfd;              /* that directory, opened when it starts */
	deadline startstop;
	deadline deadline;
	int timeout;
	pid_t pid;
	pid_t setuppid;
	pid_t finishpid;
	int wstatus;
	int log_out[2];         /* process writes to log_out[1] */
	int log_in[2];          /* process reads from log_in[0] */
	int readypipe;          /* process writes to readypipe when ready */
#ifdef DEBUG
	enum process_state state;
#else
	char /* enum process_state */ state;
#endif
	char seen;
	char has_fdstore;       /* its directory has an fdstore file */
	int cgevents;           /* its cgroup's cgroup.events while what its
	                           processes left there dies (kill_leftovers) */
} services[MAXSV];

#define FIXFD 3
struct pollfd fds[FIXFD + 2*MAXSV];   /* a readiness pipe and a cgroup.events each */

#define IS_LOG(i) (services[i].log_in[0] != -1)
/* stopped last at shutdown, once every other service is down: the log
   services, and one with an fd store, which may hold the others' output
   (journald) */
#define STOPS_LAST(i) (IS_LOG(i) || services[i].has_fdstore)
#define PENDING_FD (-666)

int max_service;
int controlsock;
int nullfd;
int selfpipe[2];
int globallog[2];
DIR *notifydir;
char notifypath[256];
const char *control_socket_path;
const char *servicedir = "/etc/nitro";
const char *journal_path = "/run/systemd/journal/stdout";
const char *cgroup_root;        /* the cgroup2 tree services' go in, or none */

/* the fd store: descriptors services with an fdstore file gave nitro to
 * keep (sd_notify's FDSTORE=1, on the socket NOTIFY_SOCKET names),
 * handed back each time the service starts again (LISTEN_FDS) */
#define FDSTOREMAX 1024
struct {
	int fd;
	char name[64];          /* the service whose it is */
} fdstore[FDSTOREMAX];
int nfdstore;
int sdnotifysock = -1;
char sdnotifypath[sizeof ((struct sockaddr_un *)0)->sun_path];

long total_reaps;
long total_sv_reaps;

int pid1;
int real_pid1;
char **nitro_argv;

volatile sig_atomic_t want_rescan;
volatile sig_atomic_t want_shutdown;
volatile sig_atomic_t want_reboot;

static ssize_t
safe_write(int fd, const char *buf, size_t len)
{
	size_t off = 0;
	while (off < len) {
		ssize_t r = write(fd, buf + off, len - off);
		if (r == -1 && errno == EINTR)
			continue;
		if (r == -1)
			return -1;
		if (r == 0) {  /* can't happen */
			errno = EIO;
			return -1;
		}
		off += r;
	}
	return off;
}

static char *
stecpy(char *dst, char *end, const char *src)
{
	if (dst >= end)
		return dst;

	while (dst < end && (*dst = *src))
		src++, dst++;

	if (dst == end)
		dst[-1] = 0;

	return dst;
}

static char *
steprl(char *dst, char *end, long n)
{
	if (dst >= end)
		return end;

	char buf[24];
	char *s = buf + sizeof buf;
	*--s = 0;

	unsigned long u = n < 0 ? -n : n;

	do {
		*--s = '0' + (u % 10);
		u /= 10;
	} while (u);

	if (n < 0)
		*--s = '-';

	return stecpy(dst, end, s);
}

size_t
sprn(char *out, char *oute, const char *fmt, ...)
{
	char *outs = out;
	va_list ap;

	va_start(ap, fmt);

	for (const char *s = fmt; *s && out < oute; s++) {
		if (*s == '%') {
			s++;
			if (*s == 's')
				out = stecpy(out, oute, va_arg(ap, char *));
			else
				abort();
		} else {
			*out++ = *s;
		}
	}

	*out = 0;

	va_end(ap);

	return out - outs;
}

int
prn(int fd, const char *fmt, ...)
{
	char buf[2048];
	char *out = buf;
	char *oute = buf + sizeof buf;
	va_list ap;

	va_start(ap, fmt);

	for (const char *s = fmt; *s && out < oute; s++) {
		if (*s == '%') {
			s++;
			if (*s == 'd')
				out = steprl(out, oute, (int)va_arg(ap, int));
			else if (*s == 's')
				out = stecpy(out, oute, va_arg(ap, char *));
			else
				abort();
		} else {
			*out++ = *s;
		}
	}

	va_end(ap);

	return safe_write(fd, buf, out - buf);
}

static int
exec1(const char *cmd, const char *arg)
{
	char *const argv[3] = { (char *)cmd, (char *)arg, 0 };
	return execve(cmd, argv, child_environ);
}

static int
exec3(const char *cmd, const char *arg1, char *arg2, char *arg3)
{
	char *const argv[5] = { (char *)cmd, (char *)arg1, (char *)arg2, (char *)arg3, 0 };
	return execve(cmd, argv, child_environ);
}

/* service_dir: the directory of service NAME (of its template name@
 * for an instance name@x) into BUF: the last directory of the search
 * list servicedir that has one, so a later directory overrides an
 * earlier one; -1 if none has it. */
int
service_dir(const char *name, char *buf, char *bufe)
{
	char pat[PATH_MAX];
	char *n = pat + sprn(pat, pat + sizeof pat, "{%s}/", servicedir);
	stecpy(n, pat + sizeof pat, name);
	char *instance = strchr(n, '@');
	if (instance)
		instance[1] = 0;

	glob_t g;
	int r = glob(pat, GLOB_PATHS | GLOB_ONLYDIR, 0, &g);
	if (r == 0)
		stecpy(buf, bufe, g.gl_pathv[g.gl_pathc - 1]);
	globfree(&g);
	return r == 0 ? 0 : -1;
}

/* sys_file: SYS's FILE (setup, finish, fatal, ...) into BUF. */
int
sys_file(const char *file, char *buf, char *bufe)
{
	if (service_dir("SYS", buf, bufe) < 0)
		return -1;
	sprn(buf + strlen(buf), bufe, "/%s", file);
	return 0;
}

int
panic()
{
	char path[PATH_MAX];
	if (sys_file("fatal", path, path + sizeof path) == 0)
		exec1(path, 0);
	exit(111);
}

#define fatal(...) do { prn(2, "- nitro: " __VA_ARGS__); panic(); } while (0)
#define fatal_no_panic(...) do { prn(2, "- nitro: " __VA_ARGS__); exit(111); } while (0)
#ifdef DEBUG
#define dprn(...) prn(2, __VA_ARGS__)
#else
#define dprn(...) {}
#endif

int
stat_slash(const char *dir, const char *name, struct stat *st)
{
	char buf[PATH_MAX];
	sprn(buf, buf + sizeof buf, "%s/%s", dir, name);
	return stat(buf, st);
}

#ifndef O_PATH
#define O_PATH O_RDONLY
#endif

/* take_dir: service I's directory opened as its dirfd, the one before
 * closed.  Everything nitro reads of a service (setup, run, finish,
 * notification-fd, down-signal, log) is read through it, so a service
 * is stopped by the directory it started from even once that is gone
 * from where nitro found it (a package removed, a Reexec into a mount
 * namespace without it).  -1 if it can't be opened, errno set. */
static int
take_dir(int i)
{
	if (services[i].dirfd >= 0)
		close(services[i].dirfd);
	services[i].dirfd = open(services[i].dir, O_PATH | O_DIRECTORY | O_CLOEXEC);
	services[i].has_fdstore = services[i].dirfd >= 0 &&
	    faccessat(services[i].dirfd, "fdstore", F_OK, 0) == 0;
	return services[i].dirfd;
}

/* stat_at: NAME in service I's directory, as stat(2) sees it. */
static int
stat_at(int i, const char *name, struct stat *st)
{
	return fstatat(services[i].dirfd, name, st, 0);
}

static int
chdir_at(int i, char **instance)
{
	*instance = strchr(services[i].name, '@');
	if (*instance)
		(*instance)++;
	return fchdir(services[i].dirfd);
}

int
valid_service_name(const char *name)
{
	if (!name[0])
		return 0;
	if (name[0] == '.')
		return 0;
	if (strcmp(name, "SYS") == 0)
		return 0;

	size_t i;
	for (i = 0; name[i]; i++)
		if (name[i] == '/' || name[i] == ',' || name[i] == '\n')
			return 0;

	if (name[i - 1] == '@')
		return 0;

	return i < 64;          /* length check */
}

void process_step(int i, enum process_events ev);
void notify(int);
void slayall();

int
notification_fd(int i)
{
	int fd = openat(services[i].dirfd, "notification-fd", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;

	char num[64];
	int r = read(fd, num, sizeof num);
	close(fd);

	if (r <= 0)
		return -1;

	int n = 0;
	for (int j = 0; j < r && num[j]; j++)
		if (((unsigned int)num[j] - '0') < 10)
			n = n*10 + (num[j] - '0');
	return n;
}

/* service_cgroup: service I's cgroup into BUF, as systemd names a
 * service's: CGROUP_ROOT/system.slice/NAME.service (a name starting
 * with _ escaped by another _, as systemd's cg_escape does), which
 * journald turns back into _SYSTEMD_UNIT=NAME.service for anything a
 * process in it logs.  -1 without one: no cgroup_root, or SYS, which
 * stays in nitro's. */
static int
service_cgroup(int i, char *buf, char *bufe)
{
	if (!cgroup_root || strcmp(services[i].name, "SYS") == 0)
		return -1;
	sprn(buf, bufe, services[i].name[0] == '_' ?
	    "%s/system.slice/_%s.service" : "%s/system.slice/%s.service",
	    cgroup_root, services[i].name);
	return 0;
}

/* join_cgroup: the child of service I (its setup, run or finish) moved
 * into the service's cgroup, made if missing, with every process it
 * starts after; in the child, so nitro does no more than before.
 * Nothing if cgroup_root isn't a cgroup2 file system (not mounted yet:
 * SYS/setup mounts it) or the cgroup can't be made or joined: the
 * child stays in nitro's cgroup, as before. */
static void
join_cgroup(int i)
{
#ifdef __linux__
	char path[PATH_MAX];
	char procs[PATH_MAX];
	struct statfs sfs;

	if (service_cgroup(i, path, path + sizeof path) < 0)
		return;
	if (statfs(cgroup_root, &sfs) < 0 || sfs.f_type != CGROUP2_SUPER_MAGIC)
		return;

	char *slash = strrchr(path, '/');
	*slash = 0;
	mkdir(path, 0755);      /* system.slice, if missing */
	*slash = '/';
	if (mkdir(path, 0755) < 0 && errno != EEXIST)
		return;

	sprn(procs, procs + sizeof procs, "%s/cgroup.procs", path);
	int fd = open(procs, O_WRONLY | O_CLOEXEC);
	if (fd < 0)
		return;
	(void)! write(fd, "0\n", 2);   /* 0: the writer */
	close(fd);
#else
	(void)i;
#endif
}

/* cgroup_open: FILE of service I's cgroup, opened with FLAGS; -1
 * without one (no cgroup_root, SYS, or none made). */
static int
cgroup_open(int i, const char *file, int flags)
{
	char path[PATH_MAX];

	if (service_cgroup(i, path, path + sizeof path) < 0)
		return -1;
	sprn(path + strlen(path), path + sizeof path, "/%s", file);
	return open(path, flags | O_CLOEXEC);
}

/* populated: whether the cgroup.events FD says a process is in its
 * cgroup (or below).  Reading it also rearms poll, which wakes (POLLPRI)
 * at its next change. */
static int
populated(int fd)
{
	char buf[256];
	ssize_t n = pread(fd, buf, sizeof buf - 1, 0);
	buf[n > 0 ? n : 0] = 0;
	return strstr(buf, "populated 1") != 0;
}

/* kill_leftovers: what service I's processes left in its cgroup, its own
 * (setup, run, finish) gone: a child that escaped them, a daemon one
 * started.  The cgroup.events of its cgroup if anything is left, after
 * every process in the cgroup and below it was sent SIGKILL at once
 * (cgroup.kill, which no fork or move escapes, Linux 5.14); -1 if none
 * is left, or the service keeps what it leaves: its directory has a
 * keep-leftovers file (systemd's KillMode=process; a getty, whose
 * logins' background jobs outlive them), or it has no cgroup. */
static int
kill_leftovers(int i)
{
	if (services[i].dirfd >= 0 &&
	    faccessat(services[i].dirfd, "keep-leftovers", F_OK, 0) == 0)
		return -1;
	int fd = cgroup_open(i, "cgroup.events", O_RDONLY);
	if (fd < 0)
		return -1;
	if (!populated(fd)) {
		close(fd);
		return -1;
	}

	/* how many, for the log: the cgroup's own processes */
	int n = 0;
	int procs = cgroup_open(i, "cgroup.procs", O_RDONLY);
	if (procs >= 0) {
		char buf[4096];
		ssize_t r;
		while ((r = read(procs, buf, sizeof buf)) > 0)
			for (ssize_t k = 0; k < r; k++)
				n += buf[k] == '\n';
		close(procs);
	}

	int kfd = cgroup_open(i, "cgroup.kill", O_WRONLY);
	if (kfd < 0 || write(kfd, "1", 1) != 1) {
		prn(2, "- nitro: can't kill what %s left: errno=%d\n",
		    services[i].name, errno);
		if (kfd >= 0)
			close(kfd);
		close(fd);
		return -1;
	}
	close(kfd);
	prn(2, "- nitro: %s: killed %d leftover processes\n", services[i].name, n);
	return fd;
}

/* finished: service I's finish done, or none run: what it left killed
 * (kill_leftovers) and waited for, at most TIMEOUT_SIGKILL, before it
 * is finished (leftovers_gone); at once if nothing is left.  So it
 * counts as down, and starts again, only once nothing of its last run
 * holds what the next one needs (a port, a lock). */
static void
finished(int i)
{
	services[i].cgevents = kill_leftovers(i);
	if (services[i].cgevents < 0) {
		process_step(i, EVNT_FINISHED);
		return;
	}
	services[i].timeout = TIMEOUT_SIGKILL;
	services[i].deadline = 0;
}

/* leftovers_gone: what service I left is gone, or it's waited for no
 * longer (STUCK: a process in uninterruptible sleep, which SIGKILL ends
 * only when it wakes; its cgroup is kept, and the next start uses it):
 * the service is finished. */
static void
leftovers_gone(int i, int stuck)
{
	if (stuck)
		prn(2, "- nitro: %s: leftover processes alive after SIGKILL, its cgroup kept\n",
		    services[i].name);
	close(services[i].cgevents);
	services[i].cgevents = -1;
	services[i].timeout = 0;
	services[i].deadline = 0;
	process_step(i, EVNT_FINISHED);
}

/* waiting_leftovers: whether service I is waiting for what it left to
 * die, as a Reexec leaves it: none of its own processes, yet a timeout,
 * which no other state but DELAY has without one.  The next nitro opens
 * its cgroup.events again (readopt): the descriptor is not kept. */
static int
waiting_leftovers(int i)
{
	return services[i].state != PROC_DELAY && services[i].timeout > 0 &&
	    !services[i].pid && !services[i].setuppid && !services[i].finishpid;
}

/* fdstore_prune: the fd store without the descriptors whose other end
 * is gone (the stream a journald kept: its service's end closed). */
static void
fdstore_prune()
{
	struct pollfd p[FDSTOREMAX];

	for (int k = 0; k < nfdstore; k++) {
		p[k].fd = fdstore[k].fd;
		p[k].events = 0;
	}
	if (poll(p, nfdstore, 0) <= 0)
		return;
	for (int k = nfdstore - 1; k >= 0; k--)
		if (p[k].revents & (POLLHUP | POLLERR | POLLNVAL)) {
			close(fdstore[k].fd);
			fdstore[k] = fdstore[--nfdstore];
		}
}

/* fdstore_drop: service I's stored descriptors closed: it was taken
 * down, or failed for good, not restarted. */
static void
fdstore_drop(int i)
{
	for (int k = nfdstore - 1; k >= 0; k--)
		if (strcmp(fdstore[k].name, services[i].name) == 0) {
			close(fdstore[k].fd);
			fdstore[k] = fdstore[--nfdstore];
		}
}

/* fdstore_pass: in the child of service I's run, its stored
 * descriptors moved to 3, 4, ... and named by LISTEN_FDS and
 * LISTEN_PID, as systemd passes a unit's, and NOTIFY_SOCKET, where it
 * gives nitro descriptors to keep; *ALIVE, the pipe that tells nitro
 * exec failed, lifted above them. */
static void
fdstore_pass(int i, int *alive)
{
	int n = 0;
	for (int k = 0; k < nfdstore; k++)
		if (strcmp(fdstore[k].name, services[i].name) == 0)
			n++;

	if (n > 0) {
		int tmp[FDSTOREMAX];
		int m = 0;
		*alive = fcntl(*alive, F_DUPFD_CLOEXEC, 3 + n);
		for (int k = 0; k < nfdstore; k++)
			if (strcmp(fdstore[k].name, services[i].name) == 0)
				tmp[m++] = fcntl(fdstore[k].fd, F_DUPFD_CLOEXEC, 3 + n);
		for (int k = 0; k < n; k++)
			dup2(tmp[k], 3 + k);    /* not close-on-exec */
	}

	static char sock[sizeof sdnotifypath + 16], fds[32], pid[32];
	char **env = child_environ;
	int nenv = 0;
	while (env[nenv])
		nenv++;
	static char *newenv[256];
	char **e = newenv;
	if (nenv + 4 > 256)
		return;         /* an environment too big to add to */
	int j = 0;
	for (int k = 0; k < nenv; k++)
		if (strncmp(env[k], "NOTIFY_SOCKET=", 14) != 0 &&
		    strncmp(env[k], "LISTEN_FDS=", 11) != 0 &&
		    strncmp(env[k], "LISTEN_PID=", 11) != 0 &&
		    strncmp(env[k], "LISTEN_FDNAMES=", 15) != 0)
			e[j++] = env[k];
	if (sdnotifysock >= 0) {
		sprn(sock, sock + sizeof sock, "NOTIFY_SOCKET=%s", sdnotifypath);
		e[j++] = sock;
	}
	if (n > 0) {
		steprl(stecpy(fds, fds + sizeof fds, "LISTEN_FDS="), fds + sizeof fds, n);
		steprl(stecpy(pid, pid + sizeof pid, "LISTEN_PID="), pid + sizeof pid, getpid());
		e[j++] = fds;
		e[j++] = pid;
	}
	e[j] = 0;
	child_environ = e;
}

/* handle_sdnotify_sock: sd_notify(3) messages from services: FDSTORE=1
 * with descriptors (SCM_RIGHTS) from the run process of a service with
 * an fdstore file keeps them in the fd store; every other message, and
 * the descriptors it carries, is ignored. */
void
handle_sdnotify_sock()
{
#ifdef __linux__
	for (;;) {
		char buf[4096];
		union {
			struct cmsghdr h;
			char b[CMSG_SPACE(sizeof (struct ucred)) +
			    CMSG_SPACE(sizeof (int) * 16)];
		} ctl;
		struct iovec iov = { buf, sizeof buf - 1 };
		struct msghdr mh = {
			.msg_iov = &iov, .msg_iovlen = 1,
			.msg_control = &ctl, .msg_controllen = sizeof ctl,
		};
		ssize_t r = recvmsg(sdnotifysock, &mh, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
		if (r < 0)
			return;
		buf[r] = 0;

		pid_t sender = 0;
		int *fdv = 0;
		int nfd = 0;
		for (struct cmsghdr *c = CMSG_FIRSTHDR(&mh); c; c = CMSG_NXTHDR(&mh, c)) {
			if (c->cmsg_level != SOL_SOCKET)
				continue;
			if (c->cmsg_type == SCM_CREDENTIALS) {
				struct ucred uc;
				memcpy(&uc, CMSG_DATA(c), sizeof uc);
				sender = uc.pid;
			} else if (c->cmsg_type == SCM_RIGHTS) {
				fdv = (int *)CMSG_DATA(c);
				nfd = (c->cmsg_len - CMSG_LEN(0)) / sizeof (int);
			}
		}

		int i = -1;
		for (int j = 0; j < max_service && sender > 0; j++)
			if (services[j].pid == sender && services[j].has_fdstore)
				i = j;
		int store = i >= 0 && !(mh.msg_flags & MSG_CTRUNC) &&
		    (strncmp(buf, "FDSTORE=1\n", 10) == 0 ||
		    strcmp(buf, "FDSTORE=1") == 0 ||
		    strstr(buf, "\nFDSTORE=1\n") ||
		    (strlen(buf) >= 10 && strcmp(buf + strlen(buf) - 10, "\nFDSTORE=1") == 0));
		if (store)
			fdstore_prune();
		for (int k = 0; k < nfd; k++) {
			int fd;
			memcpy(&fd, fdv + k, sizeof fd);
			if (store && nfdstore < FDSTOREMAX) {
				fdstore[nfdstore].fd = fd;
				stecpy(fdstore[nfdstore].name,
				    fdstore[nfdstore].name + sizeof fdstore[nfdstore].name,
				    services[i].name);
				nfdstore++;
			} else {
				close(fd);
			}
		}
	}
#endif
}

/* open_sdnotify_socket: NOTIFY_SOCKET's, sdnotifypath (DIR/sd-notify,
 * beside the control socket), credentials passed with each message;
 * none if it can't be made (services with an fdstore file then get no
 * NOTIFY_SOCKET) or not on Linux.  ADOPT, if not -1, is the one nitro
 * had before it re-executed itself. */
void
open_sdnotify_socket(const char *dir, int adopt)
{
	sprn(sdnotifypath, sdnotifypath + sizeof sdnotifypath, "%s/sd-notify", dir);
	sdnotifysock = adopt;
#ifdef __linux__
	if (adopt != -1)
		return;

	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	stecpy(addr.sun_path, addr.sun_path + sizeof addr.sun_path, sdnotifypath);
	unlink(sdnotifypath);
	int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	int one = 1;
	mode_t mask = umask(0077);
	if (fd < 0 ||
	    setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &one, sizeof one) < 0 ||
	    bind(fd, (struct sockaddr *)&addr, sizeof addr) < 0) {
		prn(2, "- nitro: no sd_notify socket: errno=%d\n", errno);
		if (fd >= 0)
			close(fd);
		fd = -1;
	}
	umask(mask);
	sdnotifysock = fd;
#endif
}

/* journal_stream: fds 1 and 2 of service i's child connected to
 * journald's stdout stream socket (journal_path), as systemd connects
 * a unit's: the stream header first, which names the service, so that
 * journald labels every line (SYSLOG_IDENTIFIER the service's name, and
 * _SYSTEMD_UNIT name.service, which journald takes from a root peer);
 * the priority info, a "<N>" prefix taken as a line's own, and nothing
 * forwarded.  Run in the child, never in nitro: connect is nonblocking,
 * so a journald that isn't there, isn't listening, or whose queue is
 * full fails it at once.  -1, and fds 1 and 2 untouched, if the stream
 * couldn't be made. */
static int
journal_stream(int i)
{
	struct sockaddr_un addr = { .sun_family = AF_UNIX };
	char hdr[sizeof services[i].name * 2 + 32];

	if (strlen(journal_path) >= sizeof addr.sun_path)
		return -1;
	stecpy(addr.sun_path, addr.sun_path + sizeof addr.sun_path, journal_path);

	int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	if (connect(fd, (struct sockaddr *)&addr, sizeof addr) < 0)
		goto fail;
	shutdown(fd, SHUT_RD);      /* journald never writes back */
	int flags = fcntl(fd, F_GETFL);
	if (flags < 0 || fcntl(fd, F_SETFL, flags & ~O_NONBLOCK) < 0)
		goto fail;

	size_t n = sprn(hdr, hdr + sizeof hdr, "%s\n%s.service\n6\n1\n0\n0\n0\n",
	    services[i].name, services[i].name);
	if (safe_write(fd, hdr, n) < 0)
		goto fail;

	dup2(fd, 1);
	dup2(fd, 2);
	close(fd);

	/* SIGPIPE ignored, as systemd has it for every unit
	   (IgnoreSIGPIPE=yes): journald gone (stopped, crashed, restarted)
	   closes the stream, and a service writing to it then gets EPIPE
	   instead of being killed for it */
	struct sigaction sa = { .sa_handler = SIG_IGN };
	sigaction(SIGPIPE, &sa, 0);
	return 0;

fail:
	close(fd);
	return -1;
}

/* child_output: fd 1 of service i's setup, run or finish: its log
 * service's pipe if it has one; else journald's stream (fd 2 too);
 * else LOG's pipe while LOG runs; else nitro's own, the console. */
static void
child_output(int i)
{
	if (services[i].log_out[1] != -1)
		dup2(services[i].log_out[1], 1);
	else if (journal_stream(i) == 0)
		;
	else if (globallog[1] > 0)
		dup2(globallog[1], 1);
	// else keep fd 1 to /dev/console
}

void
proc_launch(int i)
{
	services[i].setuppid = 0;

	struct stat st;
	if (stat_at(i, "run", &st) < 0 && errno == ENOENT) {
		services[i].pid = 0;
		services[i].startstop = time_now();
		services[i].state = PROC_ONESHOT;
		services[i].timeout = 0;
		services[i].deadline = 0;
		if (stat_at(i, ".", &st) < 0 && errno == ENOENT)
			goto fatal;
		notify(i);

		return;
	}

	unsigned char status;
	int alivepipefd[2];
	if (pipe2(alivepipefd, O_CLOEXEC) < 0) {
		/* pipe failed, delay */
		prn(2, "- nitro: can't create status pipe: errno=%d\n", errno);
		services[i].state = PROC_DELAY;
		services[i].timeout = DELAY_SPAWN_ERROR;
		services[i].deadline = 0;
		return;
	}

	int readypipe[2];
	int notificationfd = notification_fd(i);
	if (notificationfd <= 0) {
		services[i].readypipe = -1;
	} else {
		if (pipe2(readypipe, O_NONBLOCK | O_CLOEXEC) < 0) {
			/* pipe failed, delay */
			prn(2, "- nitro: can't create readiness pipe: errno=%d\n", errno);
			services[i].state = PROC_DELAY;
			services[i].timeout = DELAY_SPAWN_ERROR;
			services[i].deadline = 0;
			return;
		}
		services[i].readypipe = readypipe[0];
	}

	if (services[i].has_fdstore)
		fdstore_prune();

	pid_t child = fork();
	if (child == 0) {
		char *instance;
		if (chdir_at(i, &instance) < 0)
			_exit(127);

		setsid();
		join_cgroup(i);

		if (strcmp(services[i].name, "LOG") == 0) {
			dup2(globallog[0], 0);
			dup2(1, 2);
		} else {
			if (IS_LOG(i))
				dup2(services[i].log_in[0], 0);
			else
				dup2(nullfd, 0);

			child_output(i);
		}

		if (services[i].has_fdstore)
			fdstore_pass(i, &alivepipefd[1]);

		if (notificationfd > 0)
			dup2(readypipe[1], notificationfd);

		exec1("run", instance);

		status = errno;
		(void)! write(alivepipefd[1], &status, 1);
		_exit(status == ENOENT ? 127 : 126);
	} else if (child < 0) {
		/* fork failed, delay */
		prn(2, "- nitro: can't fork %s/%s: errno=%d\n", services[i].name, "run", errno);
		close(alivepipefd[0]);
		close(alivepipefd[1]);
		services[i].state = PROC_DELAY;
		services[i].pid = 0;
		services[i].wstatus = -1;
		services[i].timeout = DELAY_SPAWN_ERROR;
		services[i].deadline = 0;
		return;
	}

	close(alivepipefd[1]);
	if (read(alivepipefd[0], &status, 1) == 1) {
		prn(2, "- nitro: can't exec %s/%s: errno=%d\n", services[i].name, "run", status);
		close(alivepipefd[0]);

		switch (status) {
		case EAGAIN:
		case EIO:
		case EMFILE:
		case ENOMEM:
		case ETXTBSY:
			// probably temporary problem, retry after delay
			services[i].state = PROC_DELAY;
			services[i].wstatus = -1;
			services[i].pid = 0;
			services[i].timeout = DELAY_SPAWN_ERROR;
			services[i].deadline = 0;
			break;
		default:
fatal:			// unlikely to go away problem, go fatal
			services[i].state = PROC_FATAL;
			services[i].wstatus = -1;
			services[i].pid = 0;
			services[i].startstop = time_now();
			services[i].timeout = 0;
			services[i].deadline = 0;

			process_step(i, EVNT_EXITED);
		}
		return;
	}
	close(alivepipefd[0]);

	if (strcmp(services[i].name, "LOG") == 0)
		globallog[1] = -globallog[1];

	if (notificationfd > 0)
		close(readypipe[1]);

	services[i].pid = child;
	services[i].startstop = time_now();
	services[i].state = PROC_STARTING;
	services[i].timeout = (notificationfd == -1) ? DELAY_STARTING : 0;
	services[i].deadline = 0;

	notify(i);
}

void
proc_setup(int i)
{
	if (services[i].log_out[1] != -1)
		for (int j = 0; j < max_service; j++)
			if (j != i && services[j].log_in[1] == services[i].log_out[1]) {
				process_step(j, EVNT_WANT_UP);  // start logger
				break;
			}

	/* each start takes the directory the service is found in now */
	if (take_dir(i) < 0) {
		prn(2, "- nitro: can't open %s: errno=%d\n", services[i].dir, errno);
		services[i].state = PROC_FATAL;
		services[i].wstatus = -1;
		services[i].pid = 0;
		services[i].startstop = time_now();
		services[i].timeout = 0;
		services[i].deadline = 0;
		notify(i);
		return;
	}

	struct stat st;
	if (stat_at(i, "setup", &st) < 0 && errno == ENOENT) {
		services[i].state = PROC_SETUP;
		process_step(i, EVNT_SETUP);
		return;
	}

	pid_t child = fork();
	if (child == 0) {
		char *instance;
		if (chdir_at(i, &instance) < 0)
			_exit(111);

		setsid();
		join_cgroup(i);

		if (strcmp(services[i].name, "SYS") == 0) {
			// keep fd connected to console, acquire controlling tty
			// only works after setsid!
			ioctl(0, TIOCSCTTY, 1);
		} else {
			dup2(nullfd, 0);
		}

		child_output(i);

		exec1("setup", instance);
		_exit(111);
	} else if (child < 0) {
		/* fork failed, delay */
		prn(2, "- nitro: can't fork %s/%s: errno=%d\n",
		    services[i].name, "setup", errno);
		services[i].state = PROC_DELAY;
		services[i].timeout = DELAY_SPAWN_ERROR;
		services[i].deadline = 0;
		return;
	}

	// XXX use alivepipe?

	services[i].setuppid = child;
	services[i].startstop = time_now();
	services[i].state = PROC_SETUP;
	services[i].timeout = 0;
	services[i].deadline = 0;

	notify(i);
}

void
proc_finish(int i)
{
	if (services[i].finishpid || services[i].cgevents >= 0)
		return;

	struct stat st;
	if (stat_at(i, "finish", &st) < 0 && errno == ENOENT) {
		finished(i);
		return;
	}

	int wstatus = services[i].wstatus;
	int status;
	int signal;
	char run_status[16];
	char run_signal[16];
	if (wstatus == -1) {
		// exec failed;
		status = 111;
		signal = 0;
	} else if (WIFSIGNALED(wstatus)) {
		status = -1;
		signal = WTERMSIG(wstatus);
	} else {
		status = WEXITSTATUS(wstatus);
		signal = 0;
	}
	steprl(run_status, run_status + sizeof run_status, status);
	steprl(run_signal, run_signal + sizeof run_signal, signal);

	pid_t child = fork();
	if (child == 0) {
		char *instance;
		if (chdir_at(i, &instance) < 0)
			_exit(127);

		join_cgroup(i);
		dup2(nullfd, 0);
		child_output(i);

		setsid();

		if (strcmp(services[i].name, "SYS") == 0) {
			if (want_reboot)
				instance = (char *)"reboot";
			else
				instance = (char *)"shutdown";
		}

		exec3("finish", run_status, run_signal, instance);
		_exit(127);
	} else if (child < 0) {
		/* fork failed, skip over the finish script */
		prn(2, "- nitro: can't fork %s/%s: errno=%d\n", services[i].name, "finish", errno);
		finished(i);
		return;
	}

	services[i].finishpid = child;
	services[i].timeout = TIMEOUT_FINISH;
	services[i].deadline = 0;

	notify(i);
}

int
downsig(int i)
{
	int fd = openat(services[i].dirfd, "down-signal", O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return SIGTERM;

	char c = 't';
	(void)! read(fd, &c, 1);
	close(fd);

	return charsig(c) ? charsig(c) : SIGTERM;
}

void
proc_shutdown(int i)
{
	if (services[i].setuppid) {
		kill(services[i].setuppid, SIGTERM);
		kill(services[i].setuppid, SIGCONT);
	}

	if (services[i].pid) {
		kill(services[i].pid, downsig(i));
		kill(services[i].pid, SIGCONT);
	}

	if (strcmp(services[i].name, "LOG") == 0)
		globallog[1] = -globallog[1];

	if (services[i].state != PROC_SHUTDOWN &&
	    services[i].state != PROC_RESTART) {
		services[i].state = PROC_SHUTDOWN;
		services[i].timeout = TIMEOUT_SHUTDOWN;
		services[i].deadline = 0;
	}
}

void
proc_kill(int i)
{
	assert(services[i].state == PROC_SHUTDOWN ||
	    services[i].state == PROC_RESTART ||
	    services[i].state == PROC_ONESHOT);

	if (services[i].setuppid)
		kill(services[i].setuppid, SIGKILL);

	if (services[i].pid)
		kill(services[i].pid, SIGKILL);

	if (services[i].finishpid)
		kill(services[i].finishpid, SIGKILL);
}

void
proc_cleanup(int i)
{
	services[i].pid = 0;
	services[i].setuppid = 0;
	services[i].finishpid = 0;
	services[i].timeout = 0;
	services[i].deadline = 0;
	services[i].state = PROC_DOWN;
	services[i].startstop = time_now();

	if (services[i].readypipe != -1) {
		close(services[i].readypipe);
		services[i].readypipe = -1;
	}

	/* its cgroup gone with it, unless a process of it is left */
	char cgroup[PATH_MAX];
	if (service_cgroup(i, cgroup, cgroup + sizeof cgroup) == 0)
		rmdir(cgroup);

	if (global_state != GLBL_UP) {
		if (services[i].log_in[0] > 0) {
			close(services[i].log_in[0]);
			close(services[i].log_in[1]);
		}
		if (services[i].log_out[1] > 0) {
			close(services[i].log_out[0]);
			close(services[i].log_out[1]);
		}
		services[i].log_in[0] = -1;
		services[i].log_in[1] = -1;
		services[i].log_out[0] = -1;
		services[i].log_out[1] = -1;
	}

	notify(i);
}

static void
close_fd(int fd)
{
	if (fd < 0)
		return;

	for (int i = 0; i < max_service; i++) {
		if (services[i].log_in[0] == fd)
			services[i].log_in[0] = -1;
		if (services[i].log_in[1] == fd)
			services[i].log_in[1] = -1;
		if (services[i].log_out[0] == fd)
			services[i].log_out[0] = -1;
		if (services[i].log_out[1] == fd)
			services[i].log_out[1] = -1;
	}
	close(fd);
}

void
proc_zap(int i) {
	if (!services[i].seen) {
		/* close the log pipes and remove all references to it */
		close_fd(services[i].log_in[0]);
		close_fd(services[i].log_in[1]);

		dprn("can garbage-collect %s\n", services[i].name);

		if (services[i].dirfd >= 0)
			close(services[i].dirfd);
		fdstore_drop(i);
		if (max_service > 0) {
			services[i] = services[--max_service];
		} else {
			assert(i == 0);
			services[i] = (struct service) { 0 };
		}
	}
}

void
process_step(int i, enum process_events ev)
{
	dprn("process %s[%d] state %d step %d\n",
	    services[i].name, services[i].pid,
	    services[i].state, ev);

	/* waiting for what it left to die (finished): the service is still
	   stopping, and what it's asked meanwhile decides only what follows
	   once it is finished, as the state does for EVNT_FINISHED */
	if (services[i].cgevents >= 0) {
		if (ev == EVNT_TIMEOUT)
			leftovers_gone(i, 1);
		else if (ev == EVNT_WANT_DOWN)
			services[i].state = PROC_SHUTDOWN;
		else if (global_state == GLBL_UP && (ev == EVNT_WANT_RESTART ||
		    (ev == EVNT_WANT_UP && (services[i].state == PROC_SHUTDOWN ||
		    services[i].state == PROC_DOWN ||
		    services[i].state == PROC_FATAL))))
			services[i].state = PROC_RESTART;
		return;
	}

	switch (ev) {
	case EVNT_WANT_UP:
		if (global_state != GLBL_UP)
			break;
		switch (services[i].state) {
		case PROC_ONESHOT:
		case PROC_SETUP:
		case PROC_STARTING:
		case PROC_UP:
		case PROC_RESTART:
			/* ignore, is up */
			break;

		case PROC_SHUTDOWN:
			services[i].state = PROC_RESTART;
			break;

		case PROC_DOWN:
		case PROC_FATAL:
		case PROC_DELAY:
			proc_setup(i);
			break;
		}
		break;

	case EVNT_WANT_DOWN:
		switch (services[i].state) {
		case PROC_RESTART:
			services[i].state = PROC_SHUTDOWN;
			/* fallthrough */
		case PROC_SETUP:
		case PROC_STARTING:
		case PROC_UP:
		case PROC_SHUTDOWN:
			proc_shutdown(i);
			break;

		case PROC_ONESHOT:
			proc_finish(i);
			break;

		case PROC_FATAL:
		case PROC_DELAY:
		case PROC_DOWN:
			services[i].state = PROC_DOWN;
			services[i].timeout = 0;
			services[i].deadline = 0;
			break;
		}
		break;

	case EVNT_WANT_RESTART:
		if (global_state != GLBL_UP)
			break;
		switch (services[i].state) {
		case PROC_SETUP:
		case PROC_STARTING:
		case PROC_UP:
		case PROC_RESTART:
		case PROC_SHUTDOWN:
			proc_shutdown(i);
			services[i].state = PROC_RESTART;
			break;

		case PROC_ONESHOT:
			services[i].state = PROC_RESTART;
			proc_finish(i);
			break;

		case PROC_DOWN:
		case PROC_FATAL:
		case PROC_DELAY:
			proc_setup(i);
			break;
		}
		break;

	case EVNT_SETUP:
		switch (services[i].state) {
		case PROC_ONESHOT:
		case PROC_STARTING:
		case PROC_UP:
		case PROC_RESTART:
		case PROC_SHUTDOWN:
		case PROC_FATAL:
		case PROC_DELAY:
		case PROC_DOWN:
			assert(!"invalid state transition");

		case PROC_SETUP:
			if (global_state == GLBL_UP)
				proc_launch(i);
			else
				proc_cleanup(i);
			break;
		}
		break;

	case EVNT_EXITED:
		services[i].timeout = 0;
		services[i].deadline = 0;
		switch (services[i].state) {
		case PROC_UP:
			services[i].state = PROC_RESTART;
			proc_finish(i);
			break;

		case PROC_STARTING:
		case PROC_RESTART:
		case PROC_SHUTDOWN:
		case PROC_FATAL:
			proc_finish(i);
			break;

		case PROC_SETUP:               /* can't happen */
		case PROC_DOWN:                /* can't happen */
		case PROC_DELAY:               /* can't happen */
		case PROC_ONESHOT:             /* can't happen */
			assert(!"invalid state transition");
			break;
		}
		break;

	case EVNT_FINISHED:
		services[i].timeout = 0;
		services[i].deadline = 0;
		switch (services[i].state) {
		case PROC_UP:
		case PROC_STARTING:
		case PROC_RESTART: ;
			deadline uptime = time_now() - services[i].startstop;
			proc_cleanup(i);
			if (global_state != GLBL_UP)
				break;
			if (uptime < DELAY_RESPAWN) {
				/* delay too quick restarts */
				services[i].state = PROC_DELAY;
				services[i].timeout = DELAY_RESPAWN;
				services[i].deadline = 0;
			} else {
				proc_setup(i);
			}
			break;

		case PROC_ONESHOT:
		case PROC_SHUTDOWN:
		case PROC_DOWN:                /* set DOWN from finish script */
			fdstore_drop(i);
			proc_cleanup(i);
			proc_zap(i);
			break;

		case PROC_FATAL:
			fdstore_drop(i);
			proc_cleanup(i);
			services[i].state = PROC_FATAL;
			notify(i);
			break;

		case PROC_SETUP:               /* can't happen */
		case PROC_DELAY:               /* can't happen */
			assert(!"invalid state transition");
			break;
		}
		break;

	case EVNT_TIMEOUT:
		services[i].timeout = 0;
		services[i].deadline = 0;
		switch (services[i].state) {
		case PROC_DELAY:
			if (global_state == GLBL_WAIT_TERM)
				slayall();
			else if (global_state == GLBL_WAIT_KILL)
				global_state = GLBL_FINAL;
			else
				proc_setup(i);
			break;

		case PROC_STARTING:
			services[i].state = PROC_UP;
			notify(i);
			break;

		case PROC_RESTART:
		case PROC_SHUTDOWN:
		case PROC_ONESHOT:
			proc_kill(i);
			break;

		case PROC_UP:
		case PROC_DOWN:
		case PROC_FATAL:
		case PROC_SETUP:
			assert(!"invalid timeout handler");
			break;
		}
		break;
	}
}

void
on_signal(int sig)
{
	int old_errno = errno;

	switch (sig) {
	case SIGPIPE:           /* ignore, but don't use SIG_IGN */
		return;
	case SIGINT:
		if (real_pid1)
			want_reboot = 1;    /* Linux Ctrl-Alt-Delete */
		else
			want_shutdown = 1;
		break;
	case SIGTERM:
		want_shutdown = 1;
		break;
	case SIGHUP:
		want_rescan = 1;
		break;
	case SIGCHLD:           /* just selfpipe */
		break;
	}

	ssize_t r;
	do {
		r = write(selfpipe[1], "", 1);
	} while (r == -1 && errno == EINTR);

	errno = old_errno;
}

int
find_service(const char *name)
{
	for (int i = 0; i < max_service; i++)
		if (strcmp(services[i].name, name) == 0)
			return i;

	return -1;
}

int
add_service(const char *name)
{
	char dir[PATH_MAX];
	int found = service_dir(name, dir, dir + sizeof dir) == 0;
	int i;
	for (i = 0; i < max_service; i++)
		if (strcmp(services[i].name, name) == 0)
			goto refresh_log;

	struct stat st;
	if (strcmp(name, "SYS") != 0 &&
	    strcmp(name, ".SHUTDOWN") != 0 &&
	    (!found ||
	    (stat_slash(dir, "run", &st) != 0 &&
	    stat_slash(dir, "setup", &st) != 0))) {
		prn(2, "- nitro: no such service: %s\n", name);
		return -1;
	}

	/* else set up a new service */

	if (strlen(name) >= sizeof (services[i].name)) {
		return -1;
	} else if (max_service >= MAXSV - 1) {
		prn(2, "- nitro: too many services, limit=%d\n", MAXSV);
		return -1;
	}

	max_service++;

	stecpy(services[i].name, services[i].name + sizeof services[i].name, name);
	stecpy(services[i].dir, services[i].dir + sizeof services[i].dir, name);
	services[i].pid = 0;
	services[i].state = PROC_DELAY;
	services[i].startstop = time_now();
	services[i].timeout = 1;
	services[i].deadline = 0;

	services[i].log_in[0] = -1;
	services[i].log_in[1] = -1;

	services[i].readypipe = -1;
	services[i].dirfd = -1;
	services[i].cgevents = -1;

	if (strcmp(services[i].name, "LOG") == 0)
		services[i].log_in[0] = PENDING_FD;

refresh_log:
	if (found)
		stecpy(services[i].dir, services[i].dir + sizeof services[i].dir, dir);
	/* one not started takes the directory found now; a started one
	   keeps the one it started from (take_dir) */
	if (found && (services[i].state == PROC_DOWN ||
	    services[i].state == PROC_FATAL ||
	    services[i].state == PROC_DELAY))
		take_dir(i);
 	if (services[i].log_out[1] == PENDING_FD)
		return i;

	services[i].log_out[0] = -1;
	services[i].log_out[1] = -1;

	char log_target[PATH_MAX];
	char *instance = strchr(name, '@');
	if (instance)
		instance++;

	ssize_t r = readlinkat(services[i].dirfd, "log", log_target, sizeof log_target - 1);
	if (r < 0) {
		if (errno == EINVAL)
			prn(2, "warning: ignoring log, it is not a symlink: %s\n", name);
		if (errno == ENOENT &&
		    strncmp(services[i].name, "LOG@", 4) != 0 &&   // no loops
		    strcmp(services[i].name, "LOG") != 0 &&        // no loops
		    strcmp(services[i].name, "SYS") != 0 &&        // too soon
		    service_dir("LOG@", dir, dir + sizeof dir) == 0)
			stecpy(log_target, log_target + sizeof log_target,
			    "LOG@");
		else
			return i;
	}

	/* just interpret the last path segment as service name */
	log_target[r] = 0;
	char *target_name = strrchr(log_target, '/');
	if (target_name)
		target_name++;
	else
		target_name = log_target;

	size_t n = strlen(target_name);
	if (target_name[n-1] == '@')
		stecpy(target_name + n, log_target + sizeof log_target,
		    instance ? instance : name);

	services[i].log_out[1] = PENDING_FD;

	int created = find_service(target_name) < 0;
	int j = add_service(target_name);
	if (j < 0)
		return i;

	services[j].seen = 1; /* mark @ service used */
	if (services[j].log_in[0] == -1) {
		if (pipe2(services[j].log_in, O_CLOEXEC) < 0) {
			prn(2, "- nitro: can't create log pipe: errno=%d\n", errno);
			services[j].log_in[0] = -1;
			services[j].log_in[1] = -1;
		}
	}

	services[i].log_out[0] = services[j].log_in[0];
	services[i].log_out[1] = services[j].log_in[1];

	if (created) {
		services[j].state = PROC_DOWN;
		services[j].timeout = 0;
	}

	return i;
}

void
rescan()
{
	int i;

	for (i = 0; i < max_service; i++)
		services[i].seen = 0;

	/* every entry of every directory of the search list, in order;
	   of two of the same name, the later one's */
	glob_t dirs, ents = { 0 };
	glob(servicedir, GLOB_PATHS | GLOB_ONLYDIR, 0, &dirs);
	for (size_t d = 0; d < dirs.gl_pathc; d++) {
		char pat[PATH_MAX];
		sprn(pat, pat + sizeof pat, "%s/*", dirs.gl_pathv[d]);
		glob(pat, GLOB_APPEND, 0, &ents);
	}
	globfree(&dirs);

	for (size_t e = 0; e < ents.gl_pathc; e++) {
		char *name = strrchr(ents.gl_pathv[e], '/') + 1;
		struct stat st;

		int later = 0;
		for (size_t f = e + 1; f < ents.gl_pathc && !later; f++)
			later = strcmp(strrchr(ents.gl_pathv[f], '/') + 1, name) == 0;
		if (later)
			continue;

		if (stat(ents.gl_pathv[e], &st) < 0)
			continue;
		if (!S_ISDIR(st.st_mode))
			continue;

		if (name[strlen(name) - 1] == '@') {
			// mark parametrized services seen
			size_t prefixlen = strlen(name);
			for (i = 0; i < max_service; i++)
				if (strncmp(name, services[i].name, prefixlen) == 0 &&
				    services[i].state != PROC_DOWN) {
					services[i].seen = 1;
				}

			continue;
		}

		if (!valid_service_name(name))
			continue;

		int created = find_service(name) < 0;
		int i = add_service(name);
		if (i < 0)
			continue;

		if (created && stat_slash(ents.gl_pathv[e], "down", &st) == 0) {
			services[i].state = PROC_DOWN;
			services[i].timeout = 0;
		}

		services[i].seen = 1;
	}
	globfree(&ents);

	// iterate backwards so we can zap
	for (i = max_service - 1; i >= 0; i--) {
		if (IS_LOG(i) && services[i].state == PROC_DOWN &&
		    strchr(services[i].name, '@')) {
			services[i].seen = 0;
			for (int j = 0; j < max_service; j++)
				if (i != j && services[i].log_in[1] == services[j].log_out[1]) {
					services[i].seen = 1;
					break;
				}
		}
		if (!services[i].seen) {
			process_step(i, EVNT_WANT_DOWN);
			if (services[i].state == PROC_DOWN)
				proc_zap(i);
		}
	}
}

void
own_console()
{
	int ttyfd = open("/dev/console", O_RDWR);
	if (ttyfd < 0)
		return;
	dup2(ttyfd, 0);
	dup2(ttyfd, 1);
	dup2(ttyfd, 2);
	if (ttyfd > 2)
		close(ttyfd);
	ioctl(0, TIOCSCTTY, 1);
}

void
do_stop_services()
{
	global_state = GLBL_SHUTDOWN;

	int up = 0;
	for (int i = 0; i < max_service; i++) {
		if (STOPS_LAST(i))
			continue;

		process_step(i, EVNT_WANT_DOWN);

		if (!(services[i].state == PROC_DOWN ||
		    services[i].state == PROC_FATAL))
			up++;
	}

	if (up)
		prn(2, "- nitro: waiting for %d services to finish", up);
}

void
do_shutdown()
{
	if (global_state == GLBL_UP) {
		global_state = GLBL_WAIT_FINISH;

		if (want_reboot)
			prn(2, "- nitro: rebooting\n");
		else
			prn(2, "- nitro: shutting down\n");

		if (pid1)
			own_console();
#ifdef __linux__
		if (real_pid1)
			reboot(RB_ENABLE_CAD);
#endif

		struct stat st;
		char path[PATH_MAX];
		if (sys_file("finish", path, path + sizeof path) == 0 &&
		    stat(path, &st) == 0) {
			int b = add_service("SYS");
			services[b].state = PROC_ONESHOT;
			process_step(b, EVNT_WANT_DOWN);
			/* got zapped or is down */
			if (strcmp(services[b].name, "SYS") != 0 ||
			    services[b].state == PROC_DOWN)
				do_stop_services();
			else
				services[b].timeout = TIMEOUT_SYS_FINISH;
		} else {
			do_stop_services();
		}
	} else if (global_state == GLBL_WAIT_FINISH) {
		do_stop_services();
	}
}

/* open_control_socket: nitro's control socket, bound at its path, or
 * ADOPT, the one nitro had before it re-executed itself (reexec), still
 * bound, if not -1; and the notify directory beside it. */
void
open_control_socket(int adopt)
{
	control_socket_path = control_socket();
	char *last_slash = strrchr(control_socket_path, '/');
	if (last_slash) {
		char dir[PATH_MAX];
		memcpy(dir, control_socket_path, last_slash - control_socket_path);
		dir[last_slash - control_socket_path] = 0;
		mkdir(dir, 0700);
		// ignore errors

		sprn(notifypath, notifypath + sizeof notifypath, "%s/notify", dir);
		mkdir(notifypath, 0700);
		// ignore errors

		notifydir = opendir(notifypath);
		if (!notifydir)
			fatal("could not create notify dir %s: errno=%d\n", notifypath, errno);

		open_sdnotify_socket(dir, adopt != -1 ? sdnotifysock : -1);
	}

	if (adopt != -1) {
		controlsock = adopt;
		return;
	}

	struct sockaddr_un addr = { 0 };
	addr.sun_family = AF_UNIX;
	stecpy(addr.sun_path, addr.sun_path + sizeof addr.sun_path, control_socket_path);

	int checksock = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
	if (checksock < 0)
		fatal("check socket: errno=%d", errno);
	if (connect(checksock, (struct sockaddr *)&addr, sizeof addr) == 0)
		fatal("socket in use outside of nitro\n");
	else if (errno == EPROTOTYPE)
		fatal_no_panic("socket already in use\n");
	else if (errno == ECONNREFUSED) // stale socket, remove
		unlink(control_socket_path);
	// else if (errno == ENOENT) // socket doesn't exist, good
	// ignore other errors, fail below.
	close(checksock);

	controlsock = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (controlsock < 0)
		fatal("control socket: errno=%d", errno);

	mode_t mask = umask(0077);
	int r = bind(controlsock, (struct sockaddr *)&addr, sizeof addr);
	umask(mask);
	if (r < 0)
		fatal("could not bind control socket: errno=%d\n", errno);
}

int
notifyprefix(const char *name, const char *file)
{
	if (strncmp("ALL,", file, 4) == 0)
		return 1;

	// slashes are encoded as comma in the notify file name
	while (*name && (*name == *file || (*name == '/' && *file == ',')))
		name++, file++;

	return *name == 0 && *file == ',';
}

void
notify(int i)
{
	char notifybuf[128];
	unsigned char len = strlen(services[i].name);
	notifybuf[0] = len;
	notifybuf[1] = 0;
	notifybuf[2] = services[i].state;
	stecpy(notifybuf + 3, notifybuf + sizeof notifybuf, services[i].name);

	struct dirent *ent;
	rewinddir(notifydir);
	while ((ent = readdir(notifydir))) {
		char *name = ent->d_name;

		if (name[0] == '.')
			continue;

		if (notifyprefix(services[i].name, name)) {
			struct sockaddr_un addr = { 0 };
			addr.sun_family = AF_UNIX;

			sprn(addr.sun_path, addr.sun_path + sizeof addr.sun_path,
			    "%s/%s", notifypath, name);

			if (sendto(controlsock, notifybuf, len + 3,
			    MSG_DONTWAIT, (struct sockaddr *)&addr, sizeof addr) < 0) {
				if (errno == ECONNREFUSED) {
					// remove stale socket
					unlinkat(dirfd(notifydir), name, 0);
				}
			}
		}
	}
}

void
handle_ready_pipe(int j)
{
	char buf[256];

	for (int i = 0; i < max_service; i++) {
		if (fds[j].fd == services[i].readypipe) {
			int r = read(fds[j].fd, buf, sizeof buf);
			if (r == -1) {
				if (errno != EINTR && errno != EAGAIN) {
					dprn("read error: %d\n", errno);
				}
			} else if (memchr(buf, '\n', r)) {
				if (services[i].state == PROC_STARTING) {
					dprn("service %s is ready\n", services[i].name);
					services[i].deadline = 0;
					services[i].timeout = 0;
					services[i].state = PROC_UP;
					notify(i);
				}
			}
			if (r == 0 || (fds[j].revents & POLLHUP)) {
				close(services[i].readypipe);
				services[i].readypipe = -1;
			}
			break;
		}
	}
}

/* handle_cgevents: the cgroup.events of a service waiting for what it
 * left to die (finished) changed: finished if its cgroup is empty now */
void
handle_cgevents(int j)
{
	for (int i = 0; i < max_service; i++)
		if (fds[j].fd == services[i].cgevents) {
			if (!populated(services[i].cgevents))
				leftovers_gone(i, 0);
			break;
		}
}

#ifdef __linux__
/* Re-executing in place, keeping the services (reexec, nitroctl
 * Reexec): nitro's state goes to its next program in a memfd, as
 * text, each field followed by a NUL, its number in the environment
 * (NITRO_STATE_FD), which the next nitro takes out again (take_env).
 * The services are nitro's children and stay so across the exec, so
 * the next nitro waits for them as this one would have: none is
 * stopped or started by it.  STATE_VERSION names the format; a nitro
 * reads only its own.
 *
 * Before the version comes the way back, a preamble of two descriptors
 * kept open across the exec: the program that re-executed (its
 * /proc/self/exe) and its mount namespace (-1 when it did not change
 * namespace).  A next program that can't take the state over (another
 * format, a broken state) goes back by them (go_back), with the same
 * state, so the services are not lost and pid 1 does not panic for a
 * state it doesn't know.  That works only if every format, past and
 * future, starts so: the preamble is the one part of the state no
 * format may change. */
#define STATE_VERSION "nitro-state 4"

static char *
put_str(char *p, char *e, const char *s)
{
	p = stecpy(p, e, s);
	return p < e ? p + 1 : p;
}

static char *
put_num(char *p, char *e, long n)
{
	p = steprl(p, e, n);
	return p < e ? p + 1 : p;
}

static void
set_cloexec(int fd, int on)
{
	if (fd >= 0)
		fcntl(fd, F_SETFD, on ? FD_CLOEXEC : 0);
}

/* keep_fds: the descriptors the services' state refers to (the control
 * socket, the log pipes, the readiness pipes, the directories) kept open across exec
 * (KEEP), or closed on exec again (not KEEP), as nitro has them while
 * it runs, so that a service started later inherits none of them. */
static void
keep_fds(int keep)
{
	set_cloexec(controlsock, !keep);
	set_cloexec(globallog[0], !keep);
	set_cloexec(globallog[1] < 0 ? -globallog[1] : globallog[1], !keep);
	for (int i = 0; i < max_service; i++) {
		set_cloexec(services[i].log_in[0], !keep);
		set_cloexec(services[i].log_in[1], !keep);
		set_cloexec(services[i].log_out[0], !keep);
		set_cloexec(services[i].log_out[1], !keep);
		set_cloexec(services[i].readypipe, !keep);
		set_cloexec(services[i].dirfd, !keep);
	}
	set_cloexec(sdnotifysock, !keep);
	for (int k = 0; k < nfdstore; k++)
		set_cloexec(fdstore[k].fd, !keep);
}

/* save_state: nitro's state into FD: the preamble, the way back (SELFFD,
 * this program, and OLDNS, its namespace or -1), the format's version,
 * the globals the next nitro needs (with BINFD, the program's
 * descriptor, for it to close, and REPLY, the address of whoever
 * asked, for it to answer), then each service's record. */
static int
save_state(int fd, int selffd, int oldns, int binfd, const char *reply)
{
	char buf[PATH_MAX + 1024];
	char *e = buf + sizeof buf;
	char *p = buf;

	p = put_num(p, e, selffd);
	p = put_num(p, e, oldns);
	p = put_str(p, e, STATE_VERSION);
	p = put_num(p, e, max_service);
	p = put_num(p, e, controlsock);
	p = put_num(p, e, sdnotifysock);
	p = put_num(p, e, globallog[0]);
	p = put_num(p, e, globallog[1]);
	p = put_num(p, e, total_reaps);
	p = put_num(p, e, total_sv_reaps);
	p = put_num(p, e, binfd);
	p = put_str(p, e, reply);
	if (p == e || safe_write(fd, buf, p - buf) < 0)
		return -1;

	for (int i = 0; i < max_service; i++) {
		p = buf;
		p = put_str(p, e, services[i].name);
		p = put_str(p, e, services[i].dir);
		p = put_num(p, e, services[i].state);
		p = put_num(p, e, services[i].pid);
		p = put_num(p, e, services[i].setuppid);
		p = put_num(p, e, services[i].finishpid);
		p = put_num(p, e, services[i].wstatus);
		p = put_num(p, e, services[i].startstop);
		p = put_num(p, e, services[i].deadline);
		p = put_num(p, e, services[i].timeout);
		p = put_num(p, e, services[i].log_in[0]);
		p = put_num(p, e, services[i].log_in[1]);
		p = put_num(p, e, services[i].log_out[0]);
		p = put_num(p, e, services[i].log_out[1]);
		p = put_num(p, e, services[i].readypipe);
		p = put_num(p, e, services[i].dirfd);
		p = put_num(p, e, services[i].has_fdstore);
		if (p == e || safe_write(fd, buf, p - buf) < 0)
			return -1;
	}

	p = put_num(buf, e, nfdstore);
	if (p == e || safe_write(fd, buf, p - buf) < 0)
		return -1;
	for (int k = 0; k < nfdstore; k++) {
		p = buf;
		p = put_str(p, e, fdstore[k].name);
		p = put_num(p, e, fdstore[k].fd);
		if (p == e || safe_write(fd, buf, p - buf) < 0)
			return -1;
	}

	return 0;
}

/* take_env: the value of the environment variable NAME= (given with
 * its '='), taken out of the environment (the services inherit
 * nitro's); 0 when there is none. */
static char *
take_env(const char *name)
{
	size_t n = strlen(name);
	for (char **e = environ; *e; e++)
		if (strncmp(*e, name, n) == 0) {
			char *v = *e + n;
			do
				e[0] = e[1];
			while (*e++);
			return v;
		}
	return 0;
}

/* get_str, get_num: the next field of the state at *P, which ends at
 * E.  A state too short, or a number that is none, sets *P to 0, and
 * every field after it is empty, so restore_state checks only now and
 * then. */
static const char *
get_str(char **p, char *e)
{
	char *s = *p;
	char *nul = s ? memchr(s, 0, e - s) : 0;
	if (!nul) {
		*p = 0;
		return "";
	}
	*p = nul + 1;
	return s;
}

static long
get_num(char **p, char *e)
{
	const char *s = get_str(p, e);
	char *end;
	long n = strtol(s, &end, 10);
	if (end == s || *end)
		*p = 0;
	return n;
}

/* restore_state: nitro's state as the nitro that re-executed it saved
 * it in FD (save_state), the services as they were; REPLY, whom to
 * answer.  -1 if this program can't take it over (no state, another
 * format, a broken one), why logged, and BACK the way back read from
 * the preamble (go_back), BACK[0] -1 if not even that could be read.
 * Taken over, the way back is closed with the program's descriptor:
 * this program stays. */
static int
restore_state(int fd, int back[2], char *reply, size_t replylen)
{
	back[0] = back[1] = -1;

	struct stat st;
	if (fstat(fd, &st) < 0 || st.st_size == 0) {
		prn(2, "- nitro: re-executed without a state: errno=%d\n", errno);
		return -1;
	}
	char *s = mmap(0, st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
	if (s == MAP_FAILED) {
		prn(2, "- nitro: re-executed, but can't read its state: errno=%d\n", errno);
		return -1;
	}
	char *e = s + st.st_size;
	char *p = s;

	/* the preamble first, which every format has: from here on, a
	   state this program can't take is gone back with */
	int self = get_num(&p, e);
	int oldns = get_num(&p, e);
	if (!p) {
		prn(2, "- nitro: re-executed with a state without a way back\n");
		munmap(s, st.st_size);
		return -1;
	}
	back[0] = self;
	back[1] = oldns;

	if (strcmp(get_str(&p, e), STATE_VERSION) != 0) {
		prn(2, "- nitro: re-executed with a state of another format\n");
		goto fail;
	}
	max_service = get_num(&p, e);
	if (!p || max_service < 0 || max_service >= MAXSV)
		goto broken;
	controlsock = get_num(&p, e);
	sdnotifysock = get_num(&p, e);
	globallog[0] = get_num(&p, e);
	globallog[1] = get_num(&p, e);
	total_reaps = get_num(&p, e);
	total_sv_reaps = get_num(&p, e);
	int binfd = get_num(&p, e);
	stecpy(reply, reply + replylen, get_str(&p, e));

	for (int i = 0; i < max_service; i++) {
		stecpy(services[i].name, services[i].name + sizeof services[i].name, get_str(&p, e));
		stecpy(services[i].dir, services[i].dir + sizeof services[i].dir, get_str(&p, e));
		services[i].state = get_num(&p, e);
		services[i].pid = get_num(&p, e);
		services[i].setuppid = get_num(&p, e);
		services[i].finishpid = get_num(&p, e);
		services[i].wstatus = get_num(&p, e);
		services[i].startstop = get_num(&p, e);
		services[i].deadline = get_num(&p, e);
		services[i].timeout = get_num(&p, e);
		services[i].log_in[0] = get_num(&p, e);
		services[i].log_in[1] = get_num(&p, e);
		services[i].log_out[0] = get_num(&p, e);
		services[i].log_out[1] = get_num(&p, e);
		services[i].readypipe = get_num(&p, e);
		services[i].dirfd = get_num(&p, e);
		services[i].has_fdstore = get_num(&p, e);
		services[i].cgevents = -1;
	}
	nfdstore = get_num(&p, e);
	if (!p || nfdstore < 0 || nfdstore > FDSTOREMAX)
		goto broken;
	for (int k = 0; k < nfdstore; k++) {
		stecpy(fdstore[k].name, fdstore[k].name + sizeof fdstore[k].name, get_str(&p, e));
		fdstore[k].fd = get_num(&p, e);
	}
	if (!p)
		goto broken;

	munmap(s, st.st_size);
	close(binfd);
	close(back[0]);
	if (back[1] != -1)
		close(back[1]);
	close(fd);
	return 0;

broken:
	prn(2, "- nitro: re-executed with a broken state\n");
fail:
	munmap(s, st.st_size);
	return -1;
}

/* go_back: the way back from a re-exec whose state this program can't
 * take over (restore_state): the program that re-executed, BACK[0],
 * executed again, in its namespace BACK[1] unless it is -1, with the
 * same arguments, the environment this program was given and the same
 * state, STATEFD, read from its start again, and NITRO_REEXEC_FAILED
 * set, so that it answers whoever asked that nitro did not re-execute
 * (readopt).  The signals are still blocked, as reexec left them, and
 * every descriptor the state names still open, as nothing in main
 * before restore_state closes one; keep_fds(0) comes after.  Fatal
 * only if there is nothing left to go back to: no way back in the
 * state, a way back that fails, or a program that went back already
 * (FAILED) and can't take its own state either. */
static void
go_back(int statefd, int back[2], int failed)
{
	if (back[0] == -1 || failed)
		fatal("nothing to go back to, the services are lost\n");
	prn(2, "- nitro: going back to the program that re-executed\n");

	size_t n = 0;
	while (environ[n])
		n++;
	char *env[n + 3];
	char state_env[32];
	memcpy(env, environ, n * sizeof env[0]);
	steprl(stecpy(state_env, state_env + sizeof state_env, "NITRO_STATE_FD="),
	    state_env + sizeof state_env, statefd);
	env[n] = state_env;
	env[n + 1] = (char *)"NITRO_REEXEC_FAILED=1";
	env[n + 2] = 0;

	if (lseek(statefd, 0, SEEK_SET) < 0 ||
	    (back[1] != -1 && setns(back[1], CLONE_NEWNS) < 0))
		fatal("can't go back: errno=%d\n", errno);
	fexecve(back[0], nitro_argv, env);
	fatal("can't go back: errno=%d\n", errno);
}

/* exec_in: the exec of reexec, its last step: the program BINFD
 * executed, in the mount namespace NSFD unless it is -1, with nitro's
 * arguments and its services' environment, and NITRO_STATE_FD naming
 * STATEFD.  Returns only if it failed, the error number, nitro back in
 * its namespace OLDNS and as it was. */
static int
exec_in(int binfd, int nsfd, int oldns, int statefd)
{
	size_t n = 0;
	while (child_environ[n])
		n++;
	char *env[n + 2];
	char state_env[32];
	memcpy(env, child_environ, n * sizeof env[0]);
	steprl(stecpy(state_env, state_env + sizeof state_env, "NITRO_STATE_FD="),
	    state_env + sizeof state_env, statefd);
	env[n] = state_env;
	env[n + 1] = 0;

	int err;
	keep_fds(1);
	sigset_t all, old;
	sigfillset(&all);
	sigprocmask(SIG_BLOCK, &all, &old);
	if (nsfd == -1 || setns(nsfd, CLONE_NEWNS) == 0) {
		fexecve(binfd, nitro_argv, env);
		err = errno;
		if (nsfd != -1 && setns(oldns, CLONE_NEWNS) < 0)
			prn(2, "- nitro: can't go back to its mount namespace: errno=%d\n", errno);
	} else {
		err = errno;
	}
	sigprocmask(SIG_SETMASK, &old, 0);
	keep_fds(0);
	return err;
}

/* reexec: nitro replaced by the program BIN (nitro, the same or
 * another), in the mount namespace NS (a path such as
 * /proc/PID/ns/mnt) unless it is empty, keeping every service as it
 * is; REPLY, the address of whoever asked, which the next nitro
 * answers.  Everything that can fail is done first, in the namespace
 * nitro is in: BIN and NS opened (so the exec looks nothing up later),
 * the state saved, the descriptors it names kept open.  Then every
 * signal blocked (a service that exits meanwhile is waited for by the
 * next nitro), and setns(2) and the exec, one right after the other:
 * nitro is never in the new namespace running anything but the exec.
 * BIN's descriptor is kept open across the exec, so that BIN may be a
 * script too (run by /dev/fd/N); the next nitro closes it.  So are the
 * way back, this program and its namespace (save_state), for a next
 * program that can't take the state over.  Returns only if it failed,
 * errno set, nitro back as it was, in its namespace. */
static int
reexec(const char *bin, const char *ns, const char *reply)
{
	int binfd = -1;
	int selffd = -1;
	int nsfd = -1;
	int oldns = -1;
	int statefd = -1;
	int err = 0;

	if (global_state != GLBL_UP) {
		errno = EBUSY;
		return -1;
	}

	binfd = open(bin, O_RDONLY);
	selffd = open("/proc/self/exe", O_RDONLY);
	if (binfd < 0 || selffd < 0)
		goto fail;
	if (*ns) {
		nsfd = open(ns, O_RDONLY | O_CLOEXEC);
		oldns = open("/proc/self/ns/mnt", O_RDONLY);
		if (nsfd < 0 || oldns < 0)
			goto fail;
		/* setns refuses a mount namespace to a process sharing its
		   root and working directory with another (EINVAL), as pid 1
		   does with the kernel's threads (it is started with
		   CLONE_FS): nitro's own first */
		if (unshare(CLONE_FS) < 0)
			goto fail;
	}
	statefd = memfd_create("nitro-state", 0);
	if (statefd < 0 ||
	    save_state(statefd, selffd, oldns, binfd, reply) < 0 ||
	    lseek(statefd, 0, SEEK_SET) < 0)
		goto fail;

	prn(2, "- nitro: re-executing %s%s%s\n", bin, *ns ? " in " : "", ns);
	errno = exec_in(binfd, nsfd, oldns, statefd);

fail:
	err = errno;
	if (binfd >= 0)
		close(binfd);
	if (selffd >= 0)
		close(selffd);
	if (nsfd >= 0)
		close(nsfd);
	if (oldns >= 0)
		close(oldns);
	if (statefd >= 0)
		close(statefd);
	errno = err;
	return -1;
}
/* readopt: after a re-exec, the services kept as they were
 * (restore_state); then the service directories looked at again (a
 * service added since starts, one gone stops), whoever asked answered
 * (REPLY), anything that happened meanwhile (a service that exited)
 * handled at once (the self-pipe), and the signals blocked by reexec
 * unblocked.  FAILED: this is the program that re-executed, gone back
 * to (go_back), and whoever asked is told that nitro did not
 * re-execute. */
static void
readopt(const char *reply, int failed)
{
	if (failed)
		prn(2, "- nitro: back, not re-executed, %d services kept\n", max_service);
	else
		prn(2, "- nitro: re-executed, %d services kept\n", max_service);
	keep_fds(0);
	/* a service that was waiting for what it left to die waits again,
	   or is finished if that's gone meanwhile */
	for (int i = 0; i < max_service; i++)
		if (waiting_leftovers(i)) {
			services[i].cgevents = cgroup_open(i, "cgroup.events", O_RDONLY);
			if (services[i].cgevents < 0 || !populated(services[i].cgevents))
				leftovers_gone(i, 0);
		}
	rescan();
	if (*reply) {
		struct sockaddr_un addr = { 0 };
		unsigned char ok[] = { 0, 0, failed ? T_ESRCH : T_OK };
		addr.sun_family = AF_UNIX;
		stecpy(addr.sun_path, addr.sun_path + sizeof addr.sun_path, reply);
		sendto(controlsock, ok, sizeof ok, MSG_DONTWAIT,
		    (struct sockaddr *)&addr, sizeof addr);
	}
	(void)! write(selfpipe[1], "", 1);
	sigset_t all;
	sigfillset(&all);
	sigprocmask(SIG_UNBLOCK, &all, 0);
}
#endif

#define SPAT_U8(tag, value) \
		*reply++ = 1; \
		*reply++ = 0; \
		*reply++ = tag; \
		*reply++ = ((uint8_t)value);

#define SPAT_U32(tag, value) \
		*reply++ = 4; \
		*reply++ = 0; \
		*reply++ = tag; \
		*reply++ = ((uint32_t)value); \
		*reply++ = ((uint32_t)value) >> 8; \
		*reply++ = ((uint32_t)value) >> 16; \
		*reply++ = ((uint32_t)value) >> 24;

void
handle_control_sock()
{
	enum tags status = T_OK;
	unsigned char buf[256];
	struct sockaddr_un src;
	socklen_t srclen = sizeof src;
	ssize_t r = recvfrom(controlsock, buf, sizeof buf,
	    MSG_DONTWAIT, (struct sockaddr *)&src, &srclen);

	if (r < 0) {
		if (errno == EAGAIN)
			return;
		dprn("callback error: errno=%d\n", errno);
		return;
	}

	if (r < 3)
		return;

	// currently only the first command per socket is parsed
	int len = buf[0] | (buf[1] << 8);
	if (len > r + 3)
		return;
	enum tags cmd = buf[2];
	const char *sv = "";
	if (len < 64) {
		sv = (char *)buf + 3;
		buf[3 + len] = 0;
	}

	switch (cmd) {
	case T_CMD_LIST:
	{
		if (srclen == 0)
			return;

		char replybuf[4096];
		char *replyend = replybuf + sizeof replybuf;
		char *reply = replybuf;
		deadline now = time_now();

		for (int i = 0; i < max_service && replyend - reply > 128; i++) {
			*reply++ = 0xff;
			*reply++ = 0xff;
			*reply++ = T_SERVICE;

			char *lenpos = reply;
			*reply++ = 0;
			*reply++ = 0;
			*reply++ = T_NAME;
			char *s = services[i].name;
			while ((*reply++ = *s++))
				;
			*lenpos = s - services[i].name;

			SPAT_U8(T_STATE, services[i].state);
			SPAT_U32(T_PID, services[i].pid);
			SPAT_U32(T_WSTATUS, services[i].wstatus);
			uint32_t uptime = (now - services[i].startstop) / 1000;
			SPAT_U32(T_UPTIME, uptime);

			*reply++ = 0xfe;
			*reply++ = 0xff;
			*reply++ = T_SERVICE;
		}

		sendto(controlsock, replybuf, reply - replybuf,
		    MSG_DONTWAIT, (struct sockaddr *)&src, srclen);
		return;
	}
	case T_CMD_QUERY:
	{
		if (srclen == 0)
			return;

		int i = find_service(sv);
		if (i < 0)
			goto fail;
		char replybuf[128];
		char *reply = replybuf;
		deadline now = time_now();

		SPAT_U8(T_STATE, services[i].state);
		SPAT_U32(T_PID, services[i].pid);
		SPAT_U32(T_WSTATUS, services[i].wstatus);
		uint32_t uptime = (now - services[i].startstop) / 1000;
		SPAT_U32(T_UPTIME, uptime);

		sendto(controlsock, replybuf, reply - replybuf,
		    MSG_DONTWAIT, (struct sockaddr *)&src, srclen);
		return;
	}
	case T_CMD_INFO:
	{
		if (srclen == 0)
			return;

		char replybuf[64];
		char *reply = replybuf;

		pid_t pid = getpid();
		SPAT_U32(T_NITRO_PID, pid);
		SPAT_U32(T_PID, pid);
		SPAT_U32(T_MAX_SERVICE, max_service);
		SPAT_U32(T_TOTAL_REAPS, total_reaps);
		SPAT_U32(T_TOTAL_SV_REAPS, total_sv_reaps);
		sendto(controlsock, replybuf, reply - replybuf,
		    MSG_DONTWAIT, (struct sockaddr *)&src, srclen);
		return;
	}
	case T_CMD_UP:
	case T_CMD_DOWN:
	case T_CMD_RESTART:
	case T_CMD_READY:
	{
		if (len == 0)
			goto fail;

		int i;
		char dir[PATH_MAX];
		if ((cmd != T_CMD_DOWN || find_service("SYS") != -1) &&
		    cmd != T_CMD_READY &&
		    valid_service_name(sv) &&
		    service_dir(sv, dir, dir + sizeof dir) == 0)
			i = add_service(sv);
		else
			i = find_service(sv);
		if (i < 0)
			goto fail;
		services[i].seen = 1;

		if (cmd == T_CMD_UP)
			process_step(i, EVNT_WANT_UP);
		else if (cmd == T_CMD_DOWN)
			process_step(i, EVNT_WANT_DOWN);
		else if (cmd == T_CMD_RESTART)
			process_step(i, EVNT_WANT_RESTART);
		else if (cmd == T_CMD_READY &&
		    services[i].state == PROC_STARTING)
			process_step(i, EVNT_TIMEOUT);

		notify(i);

		goto ok;
	}
	case T_CMD_RESCAN:
		want_rescan = 1;
		goto ok;
	case T_CMD_SHUTDOWN:
		want_shutdown = 1;
		goto ok;
	case T_CMD_REBOOT:
		want_reboot = 1;
		goto ok;
	case T_CMD_SIGNAL:
		if (len < 2)
			goto fail;
		int i = find_service(sv + 1);
		if (i >= 0 && services[i].pid) {
			kill(services[i].pid, (unsigned char)sv[0]);
			goto ok;
		}
		goto fail;
#ifdef __linux__
	case T_CMD_REEXEC:
	{
		/* the program, a NUL, the namespace (or none) */
		if (len == 0 || len > r - 3 || len > (int)sizeof buf - 4)
			goto fail;
		buf[3 + len] = 0;
		char *bin = (char *)buf + 3;
		char *ns = bin + strlen(bin);
		if (ns < (char *)buf + 3 + len)
			ns++;
		reexec(bin, ns, srclen > 0 ? src.sun_path : "");
		prn(2, "- nitro: can't re-execute %s: errno=%d\n", bin, errno);
		goto fail;
	}
#endif
	default:
		status = T_ENOSYS;
		goto ok;
	}

fail:
	status = T_ESRCH;
ok:
	if (srclen > 0) {
		unsigned char reply[] = { 0, 0, status };
		sendto(controlsock, reply, sizeof reply,
		    MSG_DONTWAIT, (struct sockaddr *)&src, srclen);
	}
}

void
has_died(pid_t pid, int status)
{
	total_reaps++;

	for (int i = 0; i < max_service; i++) {
		if (services[i].setuppid == pid) {
			total_sv_reaps++;

			dprn("setup %s[%d] has died with status %d\n",
			    services[i].name, pid, status);

			services[i].setuppid = 0;

			if (services[i].state == PROC_SETUP) {
				if (WEXITSTATUS(status) == 0) {
					process_step(i, EVNT_SETUP);
				} else if (WEXITSTATUS(status) == 111) {
					services[i].state = PROC_FATAL;
					services[i].wstatus = -1;
					notify(i);
					process_step(i, EVNT_EXITED);
				} else {
					/* what it left killed; the delay
					   before it runs again is the wait */
					int fd = kill_leftovers(i);
					if (fd >= 0)
						close(fd);
					services[i].state = PROC_DELAY;
					services[i].timeout = DELAY_RESPAWN;
					services[i].deadline = 0;
				}
			}

			if (strcmp(services[i].name, "SYS") == 0 &&
			    global_state == GLBL_UP) { /* C-A-D during SYS */
				services[i].seen = 0;
				proc_cleanup(i);
				proc_zap(i);

				prn(2, "- nitro: SYS/setup finished with status %d\n", status);

				// bring up rest of the services
				rescan();
				return;
			}

			if (services[i].state == PROC_SHUTDOWN ||
			    services[i].state == PROC_RESTART) {
				// When down or restart is requested during
				// setup, skip straight to finished as the main
				// process didn't run yet.
				finished(i);
			}

			return;
		}

		if (services[i].pid == pid) {
			total_sv_reaps++;

			dprn("service %s[%d] has died with status %d\n",
			    services[i].name, pid, status);
			services[i].pid = 0;
			services[i].wstatus = status;
			process_step(i, EVNT_EXITED);

			return;
		}

		if (services[i].finishpid == pid) {
			total_sv_reaps++;

			dprn("finish script %s[%d] has died with status %d\n",
			    services[i].name, pid, status);
			services[i].finishpid = 0;

			if (strcmp(services[i].name, "SYS") == 0) {
				prn(2, "- nitro: SYS/finish finished\n");
				process_step(i, EVNT_FINISHED);
				do_stop_services();
			} else {
				finished(i);
			}

			return;
		}
	}

	dprn("reaping unknown child %d\n", pid);
}

#if defined(__linux__) || defined(__FreeBSD__)
static int
mounted(const char *dir)
{
	struct stat rootst;
	struct stat dirst;

	/* only detects toplevel mount points */
	stat("/", &rootst);
	if (stat(dir, &dirst) < 0)
		return 1;  /* can't mount if mountpoint doesn't exist */

	return rootst.st_dev != dirst.st_dev;
}
#endif

void
init_mount()
{
#ifdef __linux__
	if (access("/dev/null", F_OK) < 0 && !mounted("/dev"))
		mount("dev", "/dev", "devtmpfs", MS_NOSUID, "mode=0755");
	if (!mounted("/run"))
		mount("run", "/run", "tmpfs", MS_NOSUID | MS_NODEV, "mode=0755");
#endif
#ifdef __NetBSD__
	control_socket_path = control_socket();

	char *last_slash = strrchr(control_socket_path, '/');
	if (!last_slash)
		return;

	*last_slash = 0;

	struct stat st;
	if (stat(control_socket_path, &st) < 0)
		fatal("mountpoint %s missing: errno=%d",
		    control_socket_path, errno);

	struct tmpfs_args args = {
		.ta_version = TMPFS_ARGS_VERSION,
		 // 32MB should be enough for everyone
		.ta_size_max = 32 * 1024 * 1024,
		.ta_root_uid = st.st_uid,
		.ta_root_gid = st.st_gid,
		.ta_root_mode = st.st_mode,
	};
	if (mount(MOUNT_TMPFS, control_socket_path, MNT_NOSUID | MNT_NODEV,
	    &args, sizeof args) < 0)
		fatal("mounting %s failed: errno=%d\n",
		    control_socket_path, errno);

	*last_slash = '/';
#endif
#ifdef __FreeBSD__
        if (access("/dev/null", F_OK) < 0 && !mounted("/dev")) {
		struct iovec iov[] = {
			IOV_STR("fstype"), IOV_STR("devfs"),
			IOV_STR("fspath"), IOV_STR("/dev"),
		};
		if (nmount(iov, 4, 0) < 0)
			fatal("mounting /dev failed: errno=%d\n", errno);
	}

	control_socket_path = control_socket();

	char *last_slash = strrchr(control_socket_path, '/');
	if (!last_slash)
		return;

	*last_slash = 0;

	struct stat st;
	if (stat(control_socket_path, &st) < 0)
		fatal("mountpoint %s missing: errno=%d",
		    control_socket_path, errno);

	struct iovec iov[] = {
		IOV_STR("fstype"), IOV_STR("tmpfs"),
		IOV_STR("fspath"), { 0 },
	};
	iov[3].iov_base = (void *)control_socket_path;
	iov[3].iov_len = strlen(control_socket_path) + 1;
	if (nmount(iov, 4, 0) < 0)
		fatal("mounting %s failed: errno=%d\n",
		    control_socket_path, errno);

	*last_slash = '/';
#endif
}

void
killall()
{
	prn(2, "- nitro: sending SIGTERM to all processes\n");
	kill(-1, SIGTERM);
	kill(-1, SIGCONT);
	global_state = GLBL_WAIT_TERM;

	int i = add_service(".SHUTDOWN");
	services[i].state = PROC_DELAY;
	services[i].timeout = TIMEOUT_SIGTERM;
	services[i].deadline = 0;
}

void
slayall()
{
	prn(2, "- nitro: sending SIGKILL to all processes\n");

#ifdef __linux__
	/* On Linux, kill(-1, SIGKILL) can block indefinitely and hang the
	   current process when a process is stuck in state D, so fork and only
	   block the child.  */
	pid_t child = fork();
	if (child == 0) {
		kill(-1, SIGKILL);
		_exit(0);
	}
#else
	kill(-1, SIGKILL);
#endif

	global_state = GLBL_WAIT_KILL;

	int i = add_service(".SHUTDOWN");
	services[i].state = PROC_DELAY;
	services[i].timeout = TIMEOUT_SIGKILL;
	services[i].deadline = 0;
}

#undef CTRL

#define CHLD 0
#define CTRL 1
#define SDNT 2

int
main(int argc, char *argv[])
{
	int i;

	nitro_argv = argv;
	pid1 = real_pid1 = (getpid() == 1);
	if (pid1) {
		umask(0022);
		init_mount();
#ifdef __linux__
		if (reboot(RB_DISABLE_CAD) < 0)
			real_pid1 = 0;  /* we are in a container */
#endif
		own_console();
	}

	// can't use putenv, which pulls in realloc
	if (!getenv("PATH")) {
		envbuf[0] = (char *)"PATH=" _PATH_STDPATH;
		for (i = 1; i < ENVSIZE && environ[i - 1]; i++)
			envbuf[i] = environ[i - 1];
		envbuf[i] = 0;
		child_environ = envbuf;
	} else {
		child_environ = environ;
	}

	nullfd = open("/dev/null", O_RDONLY | O_CLOEXEC);
	if (nullfd < 0) {
		// use a closed pipe instead
		int fd[2];
		if (pipe(fd) < 0)
			fatal("pipe: errno=%d\n", errno);
		nullfd = fd[0];
		close(fd[1]);
	}
	if (nullfd <= 2) {      /* fd 0,1,2 aren't open */
		dup3(nullfd, 3, O_CLOEXEC);
		nullfd = 3;
		dup2(nullfd, 0);

		int voidfd = open("/dev/null", O_WRONLY); /* for screaming into */
		if (voidfd < 0) {
			// use a process that reads from a pipe instead
			int fd[2];
			if (pipe(fd) < 0)
				fatal("voidfd pipe: errno=%d\n", errno);
			pid_t child = fork();
			if (child < 0) {
				fatal("voidfd fork: errno=%d\n", errno);
			} else if (child == 0) {
				close(0);
				close(nullfd);
				close(fd[1]);

				char buf[1024];
				while (read(fd[0], buf, sizeof buf) != 0)
					;

				_exit(0);
			}
			voidfd = fd[1];
			close(fd[0]);
		}
		dup2(voidfd, 1);
		dup2(voidfd, 2);
		if (voidfd > 2)
			close(voidfd);
	}

	if (argc == 2)
		servicedir = argv[1];
	if (getenv("NITRO_JOURNAL"))
		journal_path = getenv("NITRO_JOURNAL");
	cgroup_root = getenv("NITRO_CGROUP");
	if (!cgroup_root && pid1)
		cgroup_root = "/sys/fs/cgroup";
	if (real_pid1 && (strcmp(servicedir, "S") == 0 || strcmp(servicedir, "single") == 0))
		servicedir = "/etc/nitro.single";

	glob_t g;
	if (glob(servicedir, GLOB_PATHS | GLOB_ONLYDIR, 0, &g) != 0)
		fatal("no service directory '%s'\n", servicedir);
	globfree(&g);

	if (pipe2(selfpipe, O_NONBLOCK | O_CLOEXEC) < 0)
		fatal("selfpipe pipe: errno=%d\n", errno);

	/* re-executed by reexec: the services as they were, and whom to
	   answer; signals are blocked until they are back.  A state this
	   program can't take is gone back with; NITRO_REEXEC_FAILED, this
	   is the program gone back to */
	int restored = 0;
	char reply[sizeof ((struct sockaddr_un *)0)->sun_path] = "";
#ifdef __linux__
	char *state = take_env("NITRO_STATE_FD=");
	int failed = take_env("NITRO_REEXEC_FAILED=") != 0;
	if (state) {
		int statefd = atoi(state);
		int back[2];
		if (restore_state(statefd, back, reply, sizeof reply) < 0)
			go_back(statefd, back, failed);
		restored = 1;
	}
#endif

	if (!restored) {
		if (pipe2(globallog, O_CLOEXEC) < 0)   // keep globallog blocking
			fatal("globallog pipe: errno=%d\n", errno);
		globallog[1] = -globallog[1];     // made active when LOG is started
	}

	sigset_t allset;
	sigfillset(&allset);
	struct sigaction sa = {
		.sa_handler = on_signal,
		.sa_mask = allset,
		.sa_flags = SA_NOCLDSTOP | SA_RESTART,
	};
	sigaction(SIGPIPE, &sa, 0);
	sigaction(SIGCHLD, &sa, 0);
	sigaction(SIGHUP, &sa, 0);
	sigaction(SIGINT, &sa, 0);
	if (!real_pid1)         // only standalone and in containers
		sigaction(SIGTERM, &sa, 0);

	open_control_socket(restored ? controlsock : -1);

	global_state = GLBL_UP;

	if (!restored)
		prn(2, "- nitro: booting\n");

	struct stat st;
	char path[PATH_MAX];
	if (restored) {
#ifdef __linux__
		readopt(reply, failed);
#endif
	} else if (sys_file("setup", path, path + sizeof path) == 0 &&
	    stat(path, &st) == 0) {
		int b = add_service("SYS");
		process_step(b, EVNT_WANT_UP);
	} else {
		if (service_dir("LOG", path, path + sizeof path) == 0) {
			int l = add_service("LOG");
			process_step(l, EVNT_WANT_UP);
		}
		rescan();
	}

	fds[CHLD].fd = selfpipe[0];
	fds[CHLD].events = POLLIN;
	fds[CTRL].fd = controlsock;
	fds[CTRL].events = POLLIN;
	fds[SDNT].fd = sdnotifysock;
	fds[SDNT].events = POLLIN;

	while (1) {
		deadline now = time_now();

		int timeout = -1;
		int max_fd = FIXFD;

		for (i = 0; i < max_service; i++) {
again:
			if (services[i].readypipe != -1) {
				fds[max_fd].fd = services[i].readypipe;
				fds[max_fd].events = POLLIN;
				max_fd++;
			}
			if (services[i].cgevents != -1) {
				fds[max_fd].fd = services[i].cgevents;
				fds[max_fd].events = POLLPRI;
				max_fd++;
			}

			if (services[i].timeout <= 0)
				continue;

			if (services[i].deadline == 0)
				services[i].deadline = now + services[i].timeout;

			if (services[i].deadline <= now) {
				process_step(i, EVNT_TIMEOUT);
				goto again;
			}

			int64_t wait_for = services[i].deadline - now;
			if (wait_for > 0) {
				if (timeout == -1 || (wait_for < timeout))
					timeout = wait_for;
			}
		}

		if (global_state == GLBL_FINAL)
			break;

		dprn("poll(timeout=%d,max_fd=%d) %d\n", timeout, max_fd, global_state);

		int r = 0;
		do {
			r = poll(fds, max_fd, timeout);
		} while (r == -1 && errno == EINTR);

		if (fds[CHLD].revents & POLLIN) {
			char ch;
			while (read(selfpipe[0], &ch, 1) == 1)
				;
			errno = 0;
		}

		while (1) {
			int wstatus = 0;
			pid_t r = waitpid(-1, &wstatus, WNOHANG);
			if (r == 0)
				break;
			if (r < 0) {
				if (errno != ECHILD)
					prn(2, "- nitro: mysterious waitpid error: %d\n", errno);
				if (global_state >= GLBL_SHUTDOWN && errno == ECHILD) {
					global_state = GLBL_FINAL;
					prn(2, " done.\n");
				}
				break;
			}
			has_died(r, wstatus);
		}

		if (fds[CTRL].revents & POLLIN) {
			handle_control_sock();
		}

		if (fds[SDNT].revents & POLLIN)
			handle_sdnotify_sock();

		for (int j = FIXFD; j < max_fd; j++) {
			if (fds[j].revents & POLLPRI)
				handle_cgevents(j);
			else if (fds[j].revents)
				handle_ready_pipe(j);
		}

		if (want_rescan) {
			rescan();
			want_rescan = 0;
		}

		if (want_shutdown || want_reboot) {
			do_shutdown();
		}

		if (global_state == GLBL_SHUTDOWN) {
			int up = 0;
			int uplog = 0;
			for (i = 0; i < max_service; i++) {
				if (!(services[i].state == PROC_DOWN ||
				    services[i].state == PROC_FATAL)) {
					up++;
					if (STOPS_LAST(i))
						uplog++;
				}
			}
			if (up) {
				prn(2, ".");
				if (up == uplog) {
					dprn("signalling %d log processes\n", uplog);
					for (int i = 0; i < max_service; i++)
						if (STOPS_LAST(i))
							process_step(i, EVNT_WANT_DOWN);
				}
			} else {
				prn(2, " done.\n");
				if (!pid1)
					break;
				killall();
			}
		}
	}

	close(controlsock);
	unlink(control_socket_path);

	if (sys_file("reincarnate", path, path + sizeof path) == 0) {
		exec1(path, 0);
		if (errno != ENOENT)
			prn(2, "- nitro: SYS/reincarnate failed to exec: errno=%d\n", errno);
	}

	if (sys_file("final", path, path + sizeof path) == 0 &&
	    access(path, X_OK) == 0) {
		prn(2, "- nitro: SYS/final starting\n");
		pid_t child = fork();
		if (child < 0) {
			prn(2, "- nitro: SYS/final failed to exec: errno=%d\n", errno);
		} else if (child == 0) {
			exec1(path, want_reboot ? "reboot" : "shutdown");
			_exit(127);
		} else {
			int wstatus = 0;
			char ch;
			while (read(selfpipe[0], &ch, 1) == 1)
				;
			poll(fds, 1, TIMEOUT_SYS_FINAL);
			if (waitpid(child, &wstatus, WNOHANG) == child) {
				prn(2, "- nitro: SYS/final finished with status %d\n", WEXITSTATUS(wstatus));
			} else {
				kill(child, SIGKILL);
				waitpid(child, &wstatus, 0);
				prn(2, "- nitro: SYS/final terminated after timeout\n");
			}
		}
	}

#if defined(__linux__) || defined(__NetBSD__) || defined(__FreeBSD__)
	if (real_pid1) {
#ifdef __linux__
		if (mount("/", "/", "", MS_REMOUNT | MS_RDONLY, "") < 0)
			prn(2, "- nitro: could not remount / read-only: errno=%d\n", errno);
		else
			prn(2, "- nitro: remounted / read-only\n");
#endif
#ifdef __NetBSD__
		char args[256];
		size_t arglen = mount(MOUNT_FFS, "/", MNT_GETARGS, &args, sizeof args);
		if (arglen > 0) {
			if (mount(MOUNT_FFS, "/", MNT_UPDATE | MNT_RDONLY, &args, arglen) < 0)
				prn(2, "- nitro: could not remount / read-only: errno=%d\n", errno);
			else
				prn(2, "- nitro: remounted / read-only\n");
		}
#endif
#ifdef __FreeBSD__
		struct iovec iov[] = {
			IOV_STR("fstype"), IOV_STR(""),
			IOV_STR("fspath"), IOV_STR("/"),
		};
		if (nmount(iov, 4, MNT_UPDATE | MNT_RDONLY) < 0)
			prn(2, "- nitro: could not remount / read-only: errno=%d\n", errno);
		else
			prn(2, "- nitro: remounted / read-only\n");
#endif

		sync();

		prn(2, "- nitro: system %s\n", want_reboot ? "reboot" : "halt");
		sleep(1);

#ifdef __linux__
		if (want_reboot)
			reboot(RB_AUTOBOOT);
		else
			reboot(RB_POWER_OFF);  // falls back to RB_HALT_SYSTEM if not possible
#endif
#ifdef __NetBSD__
		if (want_reboot)
			reboot(RB_AUTOBOOT, 0);
		else
			reboot(RB_HALT | RB_POWERDOWN, 0);
#endif
#ifdef __FreeBSD__
		if (want_reboot)
			reboot(RB_AUTOBOOT);
		else
			reboot(RB_HALT | RB_POWEROFF);
#endif

		fatal("reboot: errno=%d", errno);
	}
#endif

	if (want_reboot) {
		prn(2, "- nitro: re-execing\n");
		execv(argv[0], argv);
		fatal("could not re-exec '%s': errno=%d\n", argv[0], errno);
	}

	prn(2, "- nitro: finished\n");

	return 0;
}
