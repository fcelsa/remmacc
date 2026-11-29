/* remmaccd: the remmacc server on the Mac (docs/SERVER_STEP1.md). Shared declarations. */
#ifndef REMMACCD_H
#define REMMACCD_H
#include <stdbool.h>
#include <stdint.h>
#include "noise.h"
#include "rmcp.h"

#define RD_LABEL "it.remmacc.remmaccd"          /* keychain service (and the launchd label until 2026-11-29) */
#define RD_PAIRING_SECONDS 600

/* main.m */
void rlog(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/*
 * agent.m (2026-11-30, docs/SERVER_SCHEDULE.md): two classic LaunchAgents in ~/Library/LaunchAgents,
 * written by the app or by `remmaccd`, never by hand. The SMAppService agent (RD_OLD_AGENT_LABEL)
 * is gone: launchd pinned it to the binary it was registered with, and every rebuild left it
 * unable to spawn (EX_CONFIG, "needs LWCR update").
 *   - RD_AGENT_LABEL: the server; RunAtLoad = "Avvia al login"; restarted after a crash only.
 *   - RD_START_LABEL: only with start times: at each of them `launchctl kickstart` of the server,
 *     which leaves a server already running as it is.
 */
#define RD_AGENT_LABEL "it.remmacc.server.agent"
#define RD_START_LABEL "it.remmacc.server.start"
#define RD_OLD_AGENT_LABEL "it.remmacc.server"
#define RD_MAX_START_TIMES 4

bool rd_login_on(void);                          /* "Avvia al login" (on by default) */
void rd_set_login(bool on);
int  rd_start_times(int out[RD_MAX_START_TIMES]); /* minutes after midnight, sorted */
void rd_set_start_times(const int *mins, int n); /* duplicates dropped, at most RD_MAX_START_TIMES */
bool agent_write(void);        /* both agents from the settings; the start agent reloaded if it changed */
bool agent_ensure_loaded(void);/* agent_write, then the server agent loaded into launchd */
bool agent_loaded(const char *label);
int  agent_ctl(const char *verb, const char *label);   /* `launchctl <verb> gui/<uid>/<label>`: its status */
void agent_remove_all(void);   /* both agents out of launchd and deleted; the old one booted out */
/* The running servers of this user (the app or the agent, never a `remmaccd <command>`), this
   process excluded. */
int  rd_server_pids(int *out, int max);

/* store.m: login keychain, generic passwords of service RD_LABEL */
bool store_server_key(uint8_t priv[32], bool create);           /* loads it; creates it only if there is none */
bool store_pairing_begin(uint8_t secret[32]);                   /* new one-time secret, RD_PAIRING_SECONDS */
bool store_pairing_get(uint8_t secret[32]);                     /* the pending secret, if not expired */
void store_pairing_clear(void);
bool store_client_add(const uint8_t pub[32], const uint8_t psk[32]);
int  store_client_count(void);
/* Every paired client's key and long-term PSK, read once at the server's start. Returns the count. */
int  store_client_load(uint8_t (*pubs)[32], uint8_t (*psks)[32], int max);
int  store_client_forget_all(void);
/* The client's name (from its Hello), kept as the item's comment: attributes only, no secret. */
bool store_client_name(const uint8_t pub[32], char *out, size_t cap);
void store_client_set_name(const uint8_t pub[32], const char *name);
void store_client_forget(const uint8_t pub[32]);

/* sysinfo.m */
void sysinfo_fill(rmcp_info *info);

/* server.c */
int server_run(void);

/* What the menu bar app shows (server.c keeps it, app.m reads a copy). */
typedef struct rd_status {
    bool listening;
    char error[160];                    /* why the server is not listening (Italian, for the menu) */
    bool session;                       /* a PC is connected */
    char client[RMCP_MAX_NAME + 1];     /* its name */
    char peer[64];                      /* its address */
    bool video, input, audio, clip;
    int files;                          /* file-transfer connections */
} rd_status;

typedef struct rd_client {
    uint8_t pub[32];
    char name[RMCP_MAX_NAME + 1];       /* empty until the client has had a session */
} rd_client;

void server_set_observer(void (*fn)(void));    /* called from any thread when the status changes */
void server_get_status(rd_status *st);
void server_disconnect(void);                  /* closes the session and the file transfers */
int  server_clients(rd_client *out, int max);  /* the paired clients */
bool server_forget(const uint8_t pub[32]);     /* forgets one, and closes its connections */

/* main.m */
bool rd_pairing_string(char out[RMCP_PAIRING_LEN + 1]);   /* a new one-time pairing string */
bool rd_fingerprint(char out[24]);                        /* the server key's short fingerprint */

/* app.m: the menu bar app (no Dock icon); never returns */
int app_main(bool agent);

#endif
