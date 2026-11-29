/*
 * remmacc Server (remmaccd): the remmacc server on the Mac, an app of the menu bar (docs/SERVER_APP.md).
 *
 * Installed by build.sh as "/Applications/remmacc Server.app". Started without arguments (Finder,
 * `open`) or by its login agent (`--agent`, see agent.plist), it is the menu bar app (app.m) with
 * the server inside. From a Terminal, through the `remmaccd` script that build.sh leaves in
 * mac/server, a few commands:
 *
 *   remmaccd selftest     crypto and codec known-answer tests (RFC 7748, Noise vector, rmcp)
 *   remmaccd pair         prints a one-time pairing string (valid 10 minutes); also in the menu
 *   remmaccd status       login agent, port, server key fingerprint, paired clients
 *   remmaccd forget       removes every paired client (and restarts the server)
 *   remmaccd unregister   removes the login agent (uninstall.sh uses it)
 */
#import <Foundation/Foundation.h>
#import <ServiceManagement/ServiceManagement.h>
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

static int run_tool(const char *const argv[])
{
    pid_t pid;
    int st = 0;
    if (posix_spawn(&pid, argv[0], NULL, NULL, (char *const *)argv, environ) != 0) return -1;
    if (waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

static const char *agent_state(void)
{
    SMAppService *s = [SMAppService agentServiceWithPlistName:@RD_AGENT_LABEL ".plist"];
    switch (s.status) {
    case SMAppServiceStatusEnabled: return "enabled (starts at login, restarted after a crash)";
    case SMAppServiceStatusRequiresApproval: return "waiting for approval (System Settings > General > Login Items)";
    case SMAppServiceStatusNotRegistered: return "off";
    default: return "not found (run remmaccd from the app in /Applications)";
    }
}

/* The server keeps the paired clients in memory: it is restarted so that they are gone at once. */
static int cmd_forget(void)
{
    @autoreleasepool {
        NSString *svc = [NSString stringWithFormat:@"gui/%u/%s", getuid(), RD_AGENT_LABEL];
        const char *argv[] = { "/bin/launchctl", "kickstart", "-k", svc.UTF8String, NULL };
        int n = store_client_forget_all();
        printf("%d paired client(s) removed\n", n);
        printf(run_tool(argv) == 0 ? "Server restarted: they can no longer connect.\n"
                                   : "The login agent is not running: if the app is open, quit it and open it again.\n");
        return 0;
    }
}

static int cmd_unregister(void)
{
    @autoreleasepool {
        NSError *err = nil;
        SMAppService *s = [SMAppService agentServiceWithPlistName:@RD_AGENT_LABEL ".plist"];
        if (s.status == SMAppServiceStatusNotRegistered || s.status == SMAppServiceStatusNotFound) {
            printf("Login agent: already off\n");
            return 0;
        }
        if (![s unregisterAndReturnError:&err]) {
            fprintf(stderr, "remmaccd: cannot remove the login agent: %s\n", err.localizedDescription.UTF8String);
            return 1;
        }
        printf("Login agent removed\n");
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
        rd_fingerprint(fp);
        printf("App:             %s\n", [NSBundle mainBundle].bundlePath.UTF8String);
        printf("Login agent:     %s\n", agent_state());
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
    fprintf(stderr, "usage: remmaccd selftest | pair | status | forget | unregister\n");
    return 2;
}
