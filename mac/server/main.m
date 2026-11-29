/*
 * remmacc Server (remmaccd): the remmacc server on the Mac, an app of the menu bar (docs/SERVER_APP.md).
 *
 * Installed by build.sh as "/Applications/remmacc Server.app". Started without arguments (Finder,
 * `open`) or by its LaunchAgent (`--agent`, agent.m), it is the menu bar app (app.m) with the
 * server inside. From a Terminal, also over SSH, through the `remmaccd` script that build.sh
 * leaves in mac/server and in ~/.local/bin:
 *
 *   remmaccd start        starts the server through launchd (in the user's graphical session)
 *   remmaccd stop         stops it (a clean exit: launchd does not restart it)
 *   remmaccd restart
 *   remmaccd status       server, agent, start at login, start times, port, key, paired clients
 *   remmaccd pair         prints a one-time pairing string (valid 10 minutes); also in the menu
 *   remmaccd forget       removes every paired client (and restarts the server)
 *   remmaccd selftest     crypto and codec known-answer tests (RFC 7748, Noise vector, rmcp)
 *   remmaccd unregister   removes the agents (uninstall.sh uses it)
 */
#import <Foundation/Foundation.h>
#import <ServiceManagement/ServiceManagement.h>
#include <signal.h>
#include <fcntl.h>
#include <spawn.h>
#include <stdarg.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include "remmaccd.h"

extern char **environ;
int noise_selftest(void (*report)(const char *msg));

void rlog(const char *fmt, ...)
{
    char ts[32];
    time_t t = time(NULL);
    struct tm tm;
    va_list ap;
    localtime_r(&t, &tm);
    strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
    fprintf(stderr, "%s ", ts);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static void report(const char *msg) { printf("FAIL: %s\n", msg); }

static int cmd_selftest(void)
{
    int bad = noise_selftest(report) + rmcp_selftest(report);
    printf("%s Noise_XXpsk3_25519_AESGCM_SHA256 (RFC 7748, cacophony vector, tampering), rmcp codec\n", bad ? "FAIL" : "ok  ");
    return bad ? 1 : 0;
}

bool rd_fingerprint(char out[24])
{
    uint8_t priv[32], pub[32];
    bool ok = store_server_key(priv, false) && nc_x25519_pub(priv, pub);   /* only reads */
    nc_wipe(priv, sizeof priv);
    if (!ok) { snprintf(out, 24, "(none)"); return false; }
    snprintf(out, 24, "%02x%02x%02x%02x-%02x%02x%02x%02x", pub[0], pub[1], pub[2], pub[3], pub[4], pub[5], pub[6], pub[7]);
    return true;
}

bool rd_pairing_string(char out[RMCP_PAIRING_LEN + 1])
{
    uint8_t priv[32], pub[32], secret[32];
    bool ok = store_server_key(priv, true) && nc_x25519_pub(priv, pub) && store_pairing_begin(secret);
    if (ok) rmcp_pairing_format(pub, secret, out);
    nc_wipe(priv, sizeof priv);
    nc_wipe(secret, sizeof secret);
    return ok;
}

static int cmd_pair(void)
{
    char s[RMCP_PAIRING_LEN + 1];
    if (!rd_pairing_string(s)) {
        fprintf(stderr, "remmaccd: cannot prepare the pairing (keychain)\n");
        return 1;
    }
    printf("Pairing string, valid for %d minutes and for one client only:\n\n%s\n\n"
           "Copy it (Cmd+C): with the remmacc session's shared clipboard it reaches Windows. Then in remmacc:\n"
           "menu ... > \"Abbina il server remmacc (dagli appunti)\".\n", RD_PAIRING_SECONDS / 60, s);
    nc_wipe(s, sizeof s);
    return 0;
}

static bool port_open(void);

/* ---------- start / stop / restart (2026-11-30): through launchd, never the server here ----------
 * The server needs the user's graphical session (screen capture, input, the menu bar), so these
 * commands only ask launchd to act on the agent in that session (gui/<uid>). They work over SSH
 * for the same user while that user is logged in at the Mac. */

static bool wait_servers(bool running, int seconds)
{
    int pids[8];
    for (int i = 0; i < seconds * 10; i++) {
        if ((rd_server_pids(pids, 8) > 0) == running) return true;
        usleep(100000);
    }
    return false;
}

static int cmd_start(void)
{
    @autoreleasepool {
        int pids[8], n = rd_server_pids(pids, 8);
        if (n > 0) { printf("Already running (pid %d)\n", pids[0]); return 0; }
        if (!agent_ensure_loaded()) {
            fprintf(stderr, "remmaccd: launchd did not load the agent: is %s logged in at the Mac (not only over SSH)? "
                            "Is remmacc Server allowed in System Settings > General > Login Items?\n", getlogin() ?: "this user");
            return 1;
        }
        if (agent_ctl("kickstart", RD_AGENT_LABEL) != 0 || !wait_servers(true, 10)) {
            fprintf(stderr, "remmaccd: the server did not start: see ~/Library/Logs/remmaccd.log\n");
            return 1;
        }
        for (int i = 0; i < 100 && !port_open(); i++) usleep(100000);
        n = rd_server_pids(pids, 8);
        printf("Started (pid %d), port %d %s\n", n ? pids[0] : 0, RMCP_PORT, port_open() ? "listening" : "not listening yet");
        return 0;
    }
}

/* SIGTERM is a clean exit for the server (status 0): launchd does not restart it. */
static int cmd_stop(void)
{
    int pids[8], n = rd_server_pids(pids, 8);
    if (n == 0) { printf("Not running\n"); return 0; }
    for (int i = 0; i < n; i++) kill(pids[i], SIGTERM);
    if (!wait_servers(false, 10)) {
        fprintf(stderr, "remmaccd: the server is still running after 10 s\n");
        return 1;
    }
    printf("Stopped. It starts again at the next start time, at login (if on), or with remmaccd start.\n");
    return 0;
}

static int cmd_restart(void)
{
    int r = cmd_stop();
    return r ? r : cmd_start();
}

/* The server keeps the paired clients in memory: it is restarted so that they are gone at once. */
static int cmd_forget(void)
{
    int pids[8], n = store_client_forget_all();
    printf("%d paired client(s) removed\n", n);
    if (rd_server_pids(pids, 8) == 0) return 0;
    if (cmd_restart() == 0) printf("Server restarted: they can no longer connect.\n");
    return 0;
}

/* uninstall.sh: both agents out of launchd and deleted, the old SMAppService one turned off. */
static int cmd_unregister(void)
{
    @autoreleasepool {
        SMAppService *s = [SMAppService agentServiceWithPlistName:@RD_OLD_AGENT_LABEL ".plist"];
        agent_remove_all();
        if (s.status == SMAppServiceStatusEnabled || s.status == SMAppServiceStatusRequiresApproval)
            [s unregisterAndReturnError:nil];
        printf("Agents removed: the server no longer starts by itself\n");
        return 0;
    }
}

static bool port_open(void)
{
    struct sockaddr_in a;
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    bool ok;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons(RMCP_PORT);
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    ok = fd >= 0 && connect(fd, (struct sockaddr *)&a, sizeof a) == 0;
    if (fd >= 0) close(fd);
    return ok;
}

static int cmd_status(void)
{
    @autoreleasepool {
        char fp[24];
        int pids[8], n = rd_server_pids(pids, 8), times[RD_MAX_START_TIMES], nt = rd_start_times(times);
        rd_fingerprint(fp);
        printf("App:             %s\n", [NSBundle mainBundle].bundlePath.UTF8String);
        if (n) printf("Server:          running (pid %d)\n", pids[0]);
        else printf("Server:          not running\n");
        printf("Agent:           %s\n", agent_loaded(RD_AGENT_LABEL) ? "loaded in launchd" : "not loaded (open the app, or remmaccd start)");
        printf("Start at login:  %s\n", rd_login_on() ? "on" : "off");
        printf("Start times:     ");
        for (int i = 0; i < nt; i++) printf("%s%02d:%02d", i ? ", " : "", times[i] / 60, times[i] % 60);
        printf(nt ? " (every day; a running server is left alone)\n" : "none\n");
        printf("Port %d:       %s\n", RMCP_PORT, port_open() ? "listening" : "not listening");
        printf("Server key:      %s\n", fp);
        printf("Paired clients:  %d\n", store_client_count());
        return 0;
    }
}

int main(int argc, const char **argv)
{
    const char *cmd = argc > 1 ? argv[1] : "";
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!strcmp(cmd, "selftest")) return cmd_selftest();
    if (!strcmp(cmd, "pair")) return cmd_pair();
    if (!strcmp(cmd, "status")) return cmd_status();
    if (!strcmp(cmd, "start")) return cmd_start();
    if (!strcmp(cmd, "stop")) return cmd_stop();
    if (!strcmp(cmd, "restart")) return cmd_restart();
    if (!strcmp(cmd, "forget")) return cmd_forget();
    if (!strcmp(cmd, "unregister")) return cmd_unregister();
    if (!strcmp(cmd, "install") || !strcmp(cmd, "uninstall")) {
        fprintf(stderr, "remmaccd: the server is now an app: sh build.sh installs it, sh uninstall.sh removes it.\n");
        return 2;
    }
    if (!cmd[0] || !strcmp(cmd, "--agent") || !strcmp(cmd, "run") || !strncmp(cmd, "-psn", 4)) {
        /* The app's output goes to its log, unless started from a Terminal on purpose. */
        if (!isatty(2)) {
            NSString *log = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Logs/remmaccd.log"];
            if (freopen(log.fileSystemRepresentation, "a", stderr)) setvbuf(stderr, NULL, _IOLBF, 0);
        }
        return app_main(!strcmp(cmd, "--agent"));
    }
    fprintf(stderr, "usage: remmaccd start | stop | restart | status | pair | forget | selftest | unregister\n");
    return 2;
}
