/*
 * remmaccd: the classic LaunchAgents and the start times (2026-11-30, docs/SERVER_SCHEDULE.md).
 *
 * ~/Library/LaunchAgents/it.remmacc.server.agent.plist   the server
 *   Program = this app's executable (absolute path: nothing for launchd to resolve or pin),
 *   `--agent`, RunAtLoad = "Avvia al login", KeepAlive {SuccessfulExit = false}: restarted after a
 *   crash, never after Esci / `remmaccd stop` (a clean exit).
 * ~/Library/LaunchAgents/it.remmacc.server.start.plist   only with start times
 *   StartCalendarInterval with the times (every day); its program is launchctl itself:
 *   `kickstart gui/<uid>/it.remmacc.server.agent`, which leaves a running server alone.
 *
 * Changing "Avvia al login" only rewrites the server's file (RunAtLoad matters at the next login):
 * the running server is never reloaded, so no session is cut. Changing the times reloads only the
 * start agent. The settings live in the app's preferences (domain remmaccd).
 */
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <libproc.h>
#include <signal.h>
#include <spawn.h>
#include <string.h>
#include <sys/sysctl.h>
#include <sys/wait.h>
#include <unistd.h>
#include "remmaccd.h"

extern char **environ;

#define PREF_LOGIN @"StartAtLogin"
#define PREF_TIMES @"StartTimes"

/* ---------- settings ---------- */

bool rd_login_on(void)
{
    NSUserDefaults *d = [NSUserDefaults standardUserDefaults];
    return [d objectForKey:PREF_LOGIN] ? [d boolForKey:PREF_LOGIN] : true;
}

void rd_set_login(bool on) { [[NSUserDefaults standardUserDefaults] setBool:on forKey:PREF_LOGIN]; }

int rd_start_times(int out[RD_MAX_START_TIMES])
{
    NSArray *a = [[NSUserDefaults standardUserDefaults] arrayForKey:PREF_TIMES];
    int n = 0;
    for (id v in a) {
        int m;
        bool dup = false;
        if (![v isKindOfClass:[NSNumber class]] || n >= RD_MAX_START_TIMES) continue;
        m = [v intValue];
        if (m < 0 || m >= 24 * 60) continue;
        for (int i = 0; i < n; i++) dup |= out[i] == m;
        if (!dup) out[n++] = m;
    }
    for (int i = 1; i < n; i++)                  /* sorted: a handful of values */
        for (int j = i; j > 0 && out[j - 1] > out[j]; j--) { int t = out[j]; out[j] = out[j - 1]; out[j - 1] = t; }
    return n;
}

void rd_set_start_times(const int *mins, int n)
{
    NSMutableArray *a = [NSMutableArray array];
    for (int i = 0; i < n && a.count < RD_MAX_START_TIMES; i++)
        if (mins[i] >= 0 && mins[i] < 24 * 60 && ![a containsObject:@(mins[i])]) [a addObject:@(mins[i])];
    [[NSUserDefaults standardUserDefaults] setObject:a forKey:PREF_TIMES];
}

/* ---------- launchctl ---------- */

/* Runs launchctl with up to three arguments, its output discarded: the exit status (-1: not run). */
static int launchctl3(const char *a, const char *b, const char *c)
{
    const char *argv[] = { "/bin/launchctl", a, b, c, NULL };
    posix_spawn_file_actions_t fa;
    pid_t pid;
    int st = 0, rc;
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    rc = posix_spawn(&pid, argv[0], &fa, NULL, (char *const *)argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0 || waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static NSString *domain(void) { return [NSString stringWithFormat:@"gui/%u", getuid()]; }

int agent_ctl(const char *verb, const char *label)
{
    NSString *t = [NSString stringWithFormat:@"%@/%s", domain(), label];
    return launchctl3(verb, t.UTF8String, NULL);
}

bool agent_loaded(const char *label) { return agent_ctl("print", label) == 0; }

static NSString *plist_path(const char *label)
{
    return [NSHomeDirectory() stringByAppendingPathComponent:[NSString stringWithFormat:@"Library/LaunchAgents/%s.plist", label]];
}

static bool bootstrap(const char *label)
{
    return launchctl3("bootstrap", domain().UTF8String, plist_path(label).fileSystemRepresentation) == 0;
}

static void bootout(const char *label)
{
    agent_ctl("bootout", label);
    for (int i = 0; i < 30 && agent_loaded(label); i++) usleep(100000);
}

/* ---------- the two agents ---------- */

static NSDictionary *server_plist(void)
{
    NSString *exe = [NSBundle mainBundle].executablePath ?: @"/Applications/remmacc Server.app/Contents/MacOS/remmaccd";
    return @{
        @"Label": @RD_AGENT_LABEL,
        @"Program": exe,
        @"ProgramArguments": @[ @"remmaccd", @"--agent" ],
        @"AssociatedBundleIdentifiers": @[ @"remmaccd" ],     /* Login Items shows the app, not a binary */
        @"RunAtLoad": @(rd_login_on()),
        @"KeepAlive": @{ @"SuccessfulExit": @NO },
        @"LimitLoadToSessionType": @"Aqua",
        @"ProcessType": @"Interactive",
    };
}

static NSDictionary *start_plist(const int *mins, int n)
{
    NSMutableArray *cal = [NSMutableArray array];
    for (int i = 0; i < n; i++) [cal addObject:@{ @"Hour": @(mins[i] / 60), @"Minute": @(mins[i] % 60) }];
    return @{
        @"Label": @RD_START_LABEL,
        @"ProgramArguments": @[ @"/bin/launchctl", @"kickstart", [NSString stringWithFormat:@"%@/%s", domain(), RD_AGENT_LABEL] ],
        @"StartCalendarInterval": cal,
        @"AssociatedBundleIdentifiers": @[ @"remmaccd" ],
        @"LimitLoadToSessionType": @"Aqua",
        @"ProcessType": @"Background",
    };
}

/* Writes the file when its content differs. *changed: it did. */
static bool write_plist(const char *label, NSDictionary *d, bool *changed)
{
    NSString *p = plist_path(label);
    NSURL *u = [NSURL fileURLWithPath:p];
    NSDictionary *old = [NSDictionary dictionaryWithContentsOfURL:u error:nil];
    NSError *e = nil;
    *changed = false;
    if ([old isEqualToDictionary:d]) return true;
    [[NSFileManager defaultManager] createDirectoryAtPath:p.stringByDeletingLastPathComponent withIntermediateDirectories:YES
                                               attributes:nil error:nil];
    if (![d writeToURL:u error:&e]) {
        rlog("agents: cannot write %s: %s", label, e.localizedDescription.UTF8String);
        return false;
    }
    *changed = true;
    return true;
}

bool agent_write(void)
{
    int mins[RD_MAX_START_TIMES], n = rd_start_times(mins);
    bool changed = false, ok;
    @autoreleasepool {
        ok = write_plist(RD_AGENT_LABEL, server_plist(), &changed);
        if (changed) rlog("agents: server agent written (start at login %s)", rd_login_on() ? "on" : "off");
        if (n == 0) {
            if (agent_loaded(RD_START_LABEL)) bootout(RD_START_LABEL);
            if ([[NSFileManager defaultManager] removeItemAtPath:plist_path(RD_START_LABEL) error:nil])
                rlog("agents: no start times: start agent removed");
            return ok;
        }
        if (!write_plist(RD_START_LABEL, start_plist(mins, n), &changed)) return false;
        if (changed || !agent_loaded(RD_START_LABEL)) {
            if (agent_loaded(RD_START_LABEL)) bootout(RD_START_LABEL);
            if (!bootstrap(RD_START_LABEL)) { rlog("agents: the start agent was not loaded"); return false; }
            rlog("agents: start agent loaded with %d start time(s)", n);
        }
    }
    return ok;
}

bool agent_ensure_loaded(void)
{
    bool ok = agent_write();
    if (agent_loaded(RD_AGENT_LABEL)) return ok;
    if (!bootstrap(RD_AGENT_LABEL)) {
        rlog("agents: the server agent was not loaded (turned off in Login Items, or no graphical session?)");
        return false;
    }
    rlog("agents: server agent loaded");
    return ok;
}

void agent_remove_all(void)
{
    const char *labels[] = { RD_START_LABEL, RD_AGENT_LABEL };
    for (int i = 0; i < 2; i++) {
        if (agent_loaded(labels[i])) bootout(labels[i]);
        [[NSFileManager defaultManager] removeItemAtPath:plist_path(labels[i]) error:nil];
    }
    if (agent_loaded(RD_OLD_AGENT_LABEL)) bootout(RD_OLD_AGENT_LABEL);
}

/* ---------- running servers ---------- */

/* A remmaccd whose arguments make it a server: none (Finder, open), --agent, run, -psn_... */
static bool proc_is_server(pid_t pid)
{
    int mib[3] = { CTL_KERN, KERN_PROCARGS2, pid }, argc = 0;
    size_t len = 0;
    char *buf, *p, *end;
    bool server = false;
    if (sysctl(mib, 3, NULL, &len, NULL, 0) != 0 || len <= sizeof(int) || len > (1u << 20)) return false;
    if (!(buf = malloc(len))) return false;
    if (sysctl(mib, 3, buf, &len, NULL, 0) == 0 && len > sizeof(int)) {
        memcpy(&argc, buf, sizeof argc);
        end = buf + len;
        p = buf + sizeof(int);
        p += strnlen(p, (size_t)(end - p));            /* the executable's path */
        while (p < end && *p == 0) p++;                /* its padding */
        if (p < end) p += strnlen(p, (size_t)(end - p)) + 1;   /* argv[0] */
        if (argc <= 1) server = true;
        else if (p < end) server = !strcmp(p, "--agent") || !strcmp(p, "run") || !strncmp(p, "-psn", 4);
    }
    free(buf);
    return server;
}

int rd_server_pids(int *out, int max)
{
    int cap = proc_listallpids(NULL, 0), n, k = 0;
    pid_t *pids;
    if (cap <= 0) return 0;
    cap += 64;
    if (!(pids = calloc((size_t)cap, sizeof *pids))) return 0;
    n = proc_listallpids(pids, cap * (int)sizeof *pids);
    for (int i = 0; i < n && k < max; i++) {
        struct proc_bsdshortinfo si;
        if (pids[i] <= 0 || pids[i] == getpid()) continue;
        if (proc_pidinfo(pids[i], PROC_PIDT_SHORTBSDINFO, 0, &si, sizeof si) != (int)sizeof si) continue;
        if (si.pbsi_uid != getuid() || strncmp(si.pbsi_comm, "remmaccd", sizeof si.pbsi_comm)) continue;
        if (proc_is_server(pids[i])) out[k++] = pids[i];
    }
    free(pids);
    return k;
}
