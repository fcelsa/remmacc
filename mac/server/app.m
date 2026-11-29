/*
 * remmacc Server, the menu bar app (user, 2026-11-29): no Dock icon (LSUIElement), one icon in the
 * menu bar, with the state, the permissions, pairing, the paired PCs and the settings in its menu.
 * The server (server.c) runs on its own thread inside this process.
 *
 * How it starts:
 *   - normally as the login agent that the app registers with macOS (SMAppService, agent.plist in
 *     the bundle): started at login, restarted by launchd after a crash, not after "Esci";
 *   - opened from Finder or by build.sh: if the agent is on, it hands over to it and quits; the
 *     first time ever, it turns the agent on (the user's default) and hands over; if the user
 *     turned it off, it simply runs until "Esci".
 * Only one instance runs: a second one quits (the login agent first waits a few seconds for an
 * instance that is handing over to it).
 *
 * The menu is rebuilt each time it opens; the icon follows the status (filled while a PC uses the
 * server). Permissions are read when the menu opens: Screen Recording (CGPreflightScreenCaptureAccess)
 * and Accessibility (AXIsProcessTrusted); macOS offers no way to read the audio one.
 */
#import <Cocoa/Cocoa.h>
#import <ServiceManagement/ServiceManagement.h>
#import <ApplicationServices/ApplicationServices.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include "remmaccd.h"
#include "audio.h"

#define PREF_LOGIN_CHOSEN @"LoginAgentChosen"     /* the user has set "Avvia al login" once */
#define PANE_SCREEN @"x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"
#define PANE_AX     @"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"
#define MAX_MENU_CLIENTS 32

extern char **environ;

static NSString *const k_name = @"remmacc Server";

static SMAppService *agent_service(void)
{
    return [SMAppService agentServiceWithPlistName:@RD_AGENT_LABEL ".plist"];
}

/* `launchctl <verb> gui/<uid>/<agent label>`, its output discarded: the exit status. */
static int launchctl_agent(const char *verb)
{
    char svc[128];
    pid_t pid;
    int st = 0, rc;
    posix_spawn_file_actions_t fa;
    snprintf(svc, sizeof svc, "gui/%u/%s", getuid(), RD_AGENT_LABEL);
    const char *argv[] = { "/bin/launchctl", verb, svc, NULL };
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, "/dev/null", O_WRONLY, 0);
    posix_spawn_file_actions_addopen(&fa, 2, "/dev/null", O_WRONLY, 0);
    rc = posix_spawn(&pid, argv[0], &fa, NULL, (char *const *)argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (rc != 0 || waitpid(pid, &st, 0) < 0) return -1;
    return WIFEXITED(st) ? WEXITSTATUS(st) : -1;
}

/* launchd knows the agent: what SMAppService's "enabled" alone does not prove (2026-11-29 09:28). */
static bool agent_loaded(void) { return launchctl_agent("print") == 0; }

/* The login agent really on: registered with macOS and known to launchd. */
static bool agent_on(void) { return agent_service().status == SMAppServiceStatusEnabled && agent_loaded(); }

/* Turns the login agent on and checks that launchd has it (RunAtLoad starts it at once). A stale
   registration (enabled for macOS, unknown to launchd) is made again. why: for the user. */
static bool agent_turn_on(NSString **why)
{
    NSError *err = nil;
    if (agent_service().status == SMAppServiceStatusEnabled && !agent_loaded()) {
        rlog("login agent: enabled for macOS but unknown to launchd: registering it again");
        [agent_service() unregisterAndReturnError:nil];
    }
    if (agent_service().status != SMAppServiceStatusEnabled && ![agent_service() registerAndReturnError:&err]) {
        bool approval = agent_service().status == SMAppServiceStatusRequiresApproval;
        *why = approval ? @"da approvare in Impostazioni di Sistema > Generali > Elementi login"
                        : (err.localizedDescription ?: @"macOS non ha accettato la richiesta");
        rlog("login agent: not registered (%s)", approval ? "to approve in Login Items" : err.localizedDescription.UTF8String ?: "?");
        return false;
    }
    for (int i = 0; i < 30 && !agent_loaded(); i++) usleep(100000);
    if (!agent_loaded()) {
        *why = @"registrato, ma launchd non l'ha caricato";
        rlog("login agent: registered but launchd does not have it after 3 s");
        return false;
    }
    return true;
}

static NSArray<NSRunningApplication *> *other_instances(void)
{
    NSString *bid = [NSBundle mainBundle].bundleIdentifier ?: @"remmaccd";
    NSMutableArray *out = [NSMutableArray array];
    for (NSRunningApplication *a in [NSRunningApplication runningApplicationsWithBundleIdentifier:bid])
        if (a.processIdentifier != getpid() && kill(a.processIdentifier, 0) == 0) [out addObject:a];
    return out;
}

/*
 * The login agent's server really appeared (within 4 s). launchd can keep a job it can no longer
 * spawn: after build.sh replaced the app, kickstart said yes while every spawn failed with EX_CONFIG
 * (2026-11-29 22:46, 68 attempts), and the app, opened by hand, quit with nothing running.
 */
static bool agent_started(void)
{
    for (int i = 0; i < 40; i++) {
        if (other_instances().count) return true;
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];   /* the list updates here */
    }
    return false;
}

/*
 * A job launchd cannot spawn (EX_CONFIG): it still holds the code requirement of the binary it was
 * registered with ("needs LWCR update"). Registered again from this app, a few seconds apart: right
 * after an update the system may still hand the old one over (23:27, while the same steps worked at
 * 23:19, half an hour after the install). True once the agent's server is running.
 */
static bool agent_reregister(NSString **why)
{
    for (int attempt = 1; attempt <= 3; attempt++) {
        launchctl_agent("bootout");
        [agent_service() unregisterAndReturnError:nil];
        for (int i = 0; i < 30 && agent_loaded(); i++) usleep(100000);
        if (agent_turn_on(why) && agent_started()) {
            rlog("app opened: login agent registered again (attempt %d), handing over to it", attempt);
            return true;
        }
        [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:2.0]];
    }
    return false;
}

static void *server_thread(void *arg)
{
    (void)arg;
    server_run();          /* returns only on failure: the status says why */
    return NULL;
}

/* ---------- the icon ---------- */

/* A monitor with ⌘ on its screen, as in the app icon; filled while a PC uses the server. Template
   image: macOS tints it for the light or dark menu bar. */
static NSImage *status_icon(bool connected)
{
    NSImage *img = [NSImage imageWithSize:NSMakeSize(18, 18) flipped:NO drawingHandler:^BOOL(NSRect r) {
        (void)r;
        NSRect screen = NSMakeRect(1.5, 5.5, 15, 10.5);
        NSBezierPath *p = [NSBezierPath bezierPathWithRoundedRect:screen xRadius:2 yRadius:2];
        NSDictionary *attrs = @{
            NSFontAttributeName: [NSFont systemFontOfSize:8.5 weight:NSFontWeightSemibold],
            NSForegroundColorAttributeName: [NSColor blackColor],
        };
        NSString *cmd = @"⌘";
        NSSize ts = [cmd sizeWithAttributes:attrs];
        NSPoint at = NSMakePoint(NSMidX(screen) - ts.width / 2, NSMidY(screen) - ts.height / 2 + 0.25);
        [[NSColor blackColor] set];
        if (connected) {
            [p fill];
            [[NSGraphicsContext currentContext] setCompositingOperation:NSCompositingOperationDestinationOut];
            [cmd drawAtPoint:at withAttributes:attrs];
            [[NSGraphicsContext currentContext] setCompositingOperation:NSCompositingOperationSourceOver];
        } else {
            p.lineWidth = 1.4;
            [p stroke];
            [cmd drawAtPoint:at withAttributes:attrs];
        }
        NSRectFill(NSMakeRect(8, 2.6, 2, 3));                                            /* neck */
        [[NSBezierPath bezierPathWithRoundedRect:NSMakeRect(5, 1.5, 8, 1.6) xRadius:0.8 yRadius:0.8] fill];   /* base */
        return YES;
    }];
    img.template = YES;
    return img;
}

/* ---------- the permissions window ----------
 * One row per permission with its state (read every second) and a button: the first click makes
 * macOS show its own request, later clicks open the page of System Settings. macOS often asks to
 * quit and reopen the app after a change there: the window comes back by itself at the next start
 * while something is missing. The audio permission cannot be read: its button starts the capture
 * for a moment, which is what makes macOS ask. */

static bool null_send(void *ctx, const uint8_t *m, size_t n) { (void)ctx; (void)m; (void)n; return true; }

@interface RDPerms : NSObject <NSWindowDelegate>
@property(strong) NSWindow *win;
@property(strong) NSTextField *screenState, *axState, *audioState;
@property(strong) NSButton *screenButton, *axButton, *audioButton;
@property(strong) NSTimer *timer;
@property(assign) BOOL screenAsked, axAsked;
- (void)show;
@end

@implementation RDPerms

static NSTextField *label(NSString *s, CGFloat size, BOOL bold, NSRect frame)
{
    NSTextField *f = [NSTextField wrappingLabelWithString:s];
    f.font = bold ? [NSFont boldSystemFontOfSize:size] : [NSFont systemFontOfSize:size];
    f.frame = frame;
    return f;
}

- (NSButton *)button:(NSString *)title action:(SEL)action frame:(NSRect)frame
{
    NSButton *b = [NSButton buttonWithTitle:title target:self action:action];
    b.frame = frame;
    [self.win.contentView addSubview:b];
    return b;
}

/* One row: name and purpose on the left, state and button on the right. Returns the state field. */
- (NSTextField *)row:(NSString *)name purpose:(NSString *)purpose y:(CGFloat)y
{
    NSView *v = self.win.contentView;
    [v addSubview:label(name, 13, YES, NSMakeRect(20, y + 18, 250, 18))];
    [v addSubview:label(purpose, 11, NO, NSMakeRect(20, y, 250, 16))];
    NSTextField *st = label(@"", 12, NO, NSMakeRect(275, y + 9, 120, 18));
    [v addSubview:st];
    return st;
}

- (void)build
{
    NSView *v;
    self.win = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 560, 330)
                                           styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                             backing:NSBackingStoreBuffered defer:NO];
    self.win.title = @"Permessi di remmacc Server";
    self.win.releasedWhenClosed = NO;
    self.win.delegate = self;
    v = self.win.contentView;
    [v addSubview:label(@"remmacc Server ha bisogno di questi permessi di macOS. Concedili uno alla volta. Dopo una "
                        @"modifica in Impostazioni, macOS può chiedere di uscire e riaprire l'app: accetta, questa "
                        @"finestra torna da sola finché manca qualcosa.", 12, NO, NSMakeRect(20, 250, 520, 64))];
    self.screenState = [self row:@"Registrazione schermo" purpose:@"per il video" y:200];
    self.screenButton = [self button:@"Consenti…" action:@selector(screen:) frame:NSMakeRect(400, 204, 140, 28)];
    self.axState = [self row:@"Accessibilità" purpose:@"per tastiera e mouse" y:145];
    self.axButton = [self button:@"Consenti…" action:@selector(ax:) frame:NSMakeRect(400, 149, 140, 28)];
    self.audioState = [self row:@"Audio di sistema" purpose:@"per l'audio del Mac sul PC" y:90];
    self.audioButton = [self button:@"Richiedi…" action:@selector(audio:) frame:NSMakeRect(400, 94, 140, 28)];
    [v addSubview:label(@"Cartelle (Scrivania, Documenti, Download, volumi esterni): macOS chiede la prima volta che il "
                        @"pannello file le apre.", 11, NO, NSMakeRect(20, 44, 520, 32))];
    NSButton *close = [self button:@"Chiudi" action:@selector(close:) frame:NSMakeRect(440, 10, 100, 28)];
    close.keyEquivalent = @"\r";
    self.audioState.stringValue = @"non verificabile";
}

- (void)update
{
    bool screen = CGPreflightScreenCaptureAccess(), ax = AXIsProcessTrusted();
    self.screenState.stringValue = screen ? @"✓ concesso" : @"✗ da concedere";
    self.axState.stringValue = ax ? @"✓ concesso" : @"✗ da concedere";
    self.screenButton.enabled = !screen;
    self.axButton.enabled = !ax;
    self.screenButton.title = self.screenAsked ? @"Apri Impostazioni" : @"Consenti…";
    self.axButton.title = self.axAsked ? @"Apri Impostazioni" : @"Consenti…";
}

- (void)show
{
    if (!self.win) [self build];
    [self update];
    if (!self.timer)
        self.timer = [NSTimer scheduledTimerWithTimeInterval:1 target:self selector:@selector(tick:) userInfo:nil repeats:YES];
    [self.win center];
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [NSApp activateIgnoringOtherApps:YES];
#pragma clang diagnostic pop
    [self.win makeKeyAndOrderFront:nil];
}

- (void)tick:(NSTimer *)t { (void)t; [self update]; }

- (void)windowWillClose:(NSNotification *)n
{
    (void)n;
    [self.timer invalidate];
    self.timer = nil;
}

- (void)close:(id)s { (void)s; [self.win close]; }

- (void)screen:(id)s
{
    (void)s;
    if (!self.screenAsked) {
        self.screenAsked = YES;
        rlog("permissions: asking macOS for Screen Recording");
        CGRequestScreenCaptureAccess();          /* the system request, the first time only */
    } else {
        [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:PANE_SCREEN]];
    }
    [self update];
}

- (void)ax:(id)s
{
    (void)s;
    if (!self.axAsked) {
        self.axAsked = YES;
        rlog("permissions: asking macOS for Accessibility");
        AXIsProcessTrustedWithOptions((__bridge CFDictionaryRef)@{ (__bridge id)kAXTrustedCheckOptionPrompt: @YES });
    } else {
        [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:PANE_AX]];
    }
    [self update];
}

/* Starts the capture for two seconds on a background thread (the Mac keeps playing: mode BOTH);
   AudioDeviceStart is where macOS asks, and it waits for the answer. */
- (void)audio:(id)s
{
    (void)s;
    self.audioButton.enabled = NO;
    self.audioState.stringValue = @"richiesta in corso…";
    rlog("permissions: starting the audio capture once, so that macOS asks");
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        uint8_t st = RMCP_AUDIO_STOPPED;
        audio *a = audio_start(RMCP_AUDIO_BOTH, null_send, NULL, "permissions", &st);
        if (a) { sleep(2); audio_stop(a); }
        dispatch_async(dispatch_get_main_queue(), ^{
            self.audioButton.enabled = YES;
            self.audioState.stringValue = st == RMCP_AUDIO_RUNNING ? @"chiesto: se hai consentito, è a posto"
                                        : st == RMCP_AUDIO_UNSUPPORTED ? @"serve macOS 14.2" : @"non riuscito (vedi il log)";
        });
    });
}

@end

/* ---------- the app ---------- */

@interface RDApp : NSObject <NSApplicationDelegate, NSMenuDelegate>
@property(strong) NSStatusItem *item;
@property(strong) NSMenu *menu;
@property(assign) BOOL agent;
@property(assign) int lastIcon;          /* -1 unknown, 0 idle, 1 connected */
@property(strong) RDPerms *perms;
- (void)refresh;
@end

static RDApp *g_app;

static void status_changed(void)
{
    dispatch_async(dispatch_get_main_queue(), ^{ [g_app refresh]; });
}

static bool in_use(const rd_status *st) { return st->session && (st->video || st->clip || st->audio); }

@implementation RDApp

- (void)applicationDidFinishLaunching:(NSNotification *)n
{
    (void)n;
    self.lastIcon = -1;
    self.item = [[NSStatusBar systemStatusBar] statusItemWithLength:NSSquareStatusItemLength];
    self.menu = [[NSMenu alloc] initWithTitle:k_name];
    self.menu.delegate = self;
    self.menu.autoenablesItems = NO;
    self.item.menu = self.menu;
    self.perms = [[RDPerms alloc] init];
    [self refresh];
    if (!CGPreflightScreenCaptureAccess() || !AXIsProcessTrusted()) {
        rlog("permissions missing (screen %s, accessibility %s): showing the permissions window",
             CGPreflightScreenCaptureAccess() ? "yes" : "no", AXIsProcessTrusted() ? "yes" : "no");
        [self.perms show];
    }
}

- (void)showPerms:(id)s { (void)s; [self.perms show]; }

- (void)refresh
{
    rd_status st;
    int icon;
    NSString *tip;
    server_get_status(&st);
    icon = in_use(&st) ? 1 : 0;
    if (icon != self.lastIcon) {
        self.item.button.image = status_icon(icon == 1);
        self.lastIcon = icon;
    }
    if (st.session && st.client[0]) tip = [NSString stringWithFormat:@"%@: collegato a %s", k_name, st.client];
    else if (st.listening) tip = [NSString stringWithFormat:@"%@: in ascolto", k_name];
    else tip = [NSString stringWithFormat:@"%@: non in ascolto", k_name];
    self.item.button.toolTip = tip;
}

- (NSMenuItem *)add:(NSString *)title action:(SEL)action
{
    NSMenuItem *it = [[NSMenuItem alloc] initWithTitle:title action:action keyEquivalent:@""];
    it.target = action ? self : nil;
    it.enabled = action != NULL;
    [self.menu addItem:it];
    return it;
}

- (void)menuNeedsUpdate:(NSMenu *)menu
{
    rd_status st;
    rd_client cl[MAX_MENU_CLIENTS];
    int ncl;
    NSMenuItem *it;
    SMAppService *svc = agent_service();
    (void)menu;
    server_get_status(&st);
    [self.menu removeAllItems];

    it = [self add:k_name action:NULL];
    it.attributedTitle = [[NSAttributedString alloc] initWithString:k_name
        attributes:@{ NSFontAttributeName: [NSFont boldSystemFontOfSize:[NSFont systemFontSize]] }];
    if (st.session) {
        NSMutableArray *what = [NSMutableArray array];
        if (st.video) [what addObject:@"video"];
        if (st.input) [what addObject:@"tastiera e mouse"];
        if (st.audio) [what addObject:@"audio"];
        if (st.clip) [what addObject:@"appunti"];
        [self add:[NSString stringWithFormat:@"Collegato: %s (%s)", st.client[0] ? st.client : "PC", st.peer] action:NULL];
        if (what.count) [self add:[what componentsJoinedByString:@" · "] action:NULL].indentationLevel = 1;
    } else if (st.listening) {
        [self add:[NSString stringWithFormat:@"In ascolto (porta %d)", RMCP_PORT] action:NULL];
    } else if (st.error[0]) {
        [self add:[NSString stringWithFormat:@"Non in ascolto: %s", st.error] action:NULL];
    } else {
        [self add:@"Avvio…" action:NULL];
    }
    if (st.files > 0) [self add:@"Trasferimento file in corso" action:NULL].indentationLevel = 1;

    [self.menu addItem:[NSMenuItem separatorItem]];
    [self add:@"Permessi" action:NULL];
    [self add:@"Configura i permessi…" action:@selector(showPerms:)].indentationLevel = 1;
    it = [self add:@"Registrazione schermo" action:@selector(openScreenPane:)];
    it.state = CGPreflightScreenCaptureAccess() ? NSControlStateValueOn : NSControlStateValueOff;
    it.indentationLevel = 1;
    it.toolTip = @"Serve per il video. Apre Impostazioni di Sistema > Privacy e sicurezza.";
    it = [self add:@"Accessibilità" action:@selector(openAxPane:)];
    it.state = AXIsProcessTrusted() ? NSControlStateValueOn : NSControlStateValueOff;
    it.indentationLevel = 1;
    it.toolTip = @"Serve per tastiera e mouse. Apre Impostazioni di Sistema > Privacy e sicurezza.";
    it = [self add:@"Audio di sistema" action:@selector(openScreenPane:)];
    it.indentationLevel = 1;
    it.toolTip = @"macOS non permette di verificarlo da qui: se l'audio non arriva, controlla nella sezione "
                 @"Registrazione schermo e audio di sistema.";

    [self.menu addItem:[NSMenuItem separatorItem]];
    [self add:@"Abbina un nuovo PC…" action:@selector(pair:)];
    it = [self add:@"PC abbinati" action:NULL];
    it.enabled = YES;
    it.submenu = [[NSMenu alloc] initWithTitle:@"PC abbinati"];
    ncl = server_clients(cl, MAX_MENU_CLIENTS);
    if (!ncl) {
        NSMenuItem *none = [[NSMenuItem alloc] initWithTitle:@"Nessun PC abbinato" action:NULL keyEquivalent:@""];
        none.enabled = NO;
        [it.submenu addItem:none];
    }
    for (int i = 0; i < ncl; i++) {
        NSString *title = cl[i].name[0] ? [NSString stringWithUTF8String:cl[i].name]
            : [NSString stringWithFormat:@"PC senza nome (%02x%02x%02x%02x)", cl[i].pub[0], cl[i].pub[1], cl[i].pub[2], cl[i].pub[3]];
        NSMenuItem *pc = [[NSMenuItem alloc] initWithTitle:title ?: @"PC" action:NULL keyEquivalent:@""];
        NSMenuItem *forget = [[NSMenuItem alloc] initWithTitle:@"Dimentica…" action:@selector(forget:) keyEquivalent:@""];
        forget.target = self;
        forget.representedObject = [NSData dataWithBytes:cl[i].pub length:32];
        pc.submenu = [[NSMenu alloc] initWithTitle:title ?: @"PC"];
        [pc.submenu addItem:forget];
        [it.submenu addItem:pc];
    }
    if (st.session || st.files > 0) [self add:@"Disconnetti il PC" action:@selector(disconnect:)];

    [self.menu addItem:[NSMenuItem separatorItem]];
    it = [self add:@"Avvia al login" action:@selector(toggleLogin:)];
    it.state = svc.status == SMAppServiceStatusEnabled && agent_loaded() ? NSControlStateValueOn : NSControlStateValueOff;
    if (svc.status == SMAppServiceStatusRequiresApproval) it.title = @"Avvia al login (da approvare in Impostazioni)";
    else if (svc.status == SMAppServiceStatusEnabled && it.state == NSControlStateValueOff)
        it.title = @"Avvia al login (non attivo: clic per riattivarlo)";
    [self add:@"Apri il log" action:@selector(openLog:)];
    [self add:[NSString stringWithFormat:@"Informazioni su %@", k_name] action:@selector(about:)];
    [self.menu addItem:[NSMenuItem separatorItem]];
    [self add:@"Esci" action:@selector(quit:)];
}

/* An alert in front of everything: an accessory app has no window of its own. */
- (NSModalResponse)runAlert:(NSAlert *)a
{
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    [NSApp activateIgnoringOtherApps:YES];      /* [NSApp activate] is macOS 14+, the app runs on 13 */
#pragma clang diagnostic pop
    return [a runModal];
}

- (void)openScreenPane:(id)s { (void)s; [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:PANE_SCREEN]]; }
- (void)openAxPane:(id)s { (void)s; [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:PANE_AX]]; }

- (void)pair:(id)s
{
    char str[RMCP_PAIRING_LEN + 1];
    NSAlert *a = [[NSAlert alloc] init];
    NSTextField *f;
    (void)s;
    if (!rd_pairing_string(str)) {
        a.messageText = @"Abbinamento non disponibile";
        a.informativeText = @"Il portachiavi non ha permesso di preparare l'abbinamento. Il log ha i dettagli.";
        [self runAlert:a];
        return;
    }
    a.messageText = @"Abbina un nuovo PC";
    a.informativeText = [NSString stringWithFormat:
        @"Questa stringa vale %d minuti e per un solo PC. Copiala: con gli appunti condivisi della sessione "
        @"remmacc arriva su Windows. Poi in remmacc: menu ⋯ > \"Abbina il server remmacc (dagli appunti)\".",
        RD_PAIRING_SECONDS / 60];
    f = [NSTextField wrappingLabelWithString:[NSString stringWithUTF8String:str]];
    f.selectable = YES;
    f.font = [NSFont monospacedSystemFontOfSize:12 weight:NSFontWeightRegular];
    f.preferredMaxLayoutWidth = 420;
    [f setFrameSize:NSMakeSize(420, [f sizeThatFits:NSMakeSize(420, 400)].height)];
    a.accessoryView = f;
    [a addButtonWithTitle:@"Copia e chiudi"];
    [a addButtonWithTitle:@"Chiudi"];
    if ([self runAlert:a] == NSAlertFirstButtonReturn) {
        [[NSPasteboard generalPasteboard] clearContents];
        [[NSPasteboard generalPasteboard] setString:[NSString stringWithUTF8String:str] forType:NSPasteboardTypeString];
    }
    nc_wipe(str, sizeof str);
}

- (void)forget:(NSMenuItem *)s
{
    NSData *pub = s.representedObject;
    NSAlert *a = [[NSAlert alloc] init];
    if (pub.length != 32) return;
    a.messageText = [NSString stringWithFormat:@"Dimenticare %@?", s.menu.title];
    a.informativeText = @"Questo PC non potrà più usare il server finché non viene abbinato di nuovo. "
                        @"Se è collegato ora, viene disconnesso.";
    [a addButtonWithTitle:@"Dimentica"];
    [a addButtonWithTitle:@"Annulla"];
    a.buttons[0].hasDestructiveAction = YES;
    if ([self runAlert:a] == NSAlertFirstButtonReturn) server_forget(pub.bytes);
}

- (void)disconnect:(id)s
{
    (void)s;
    server_disconnect();
}

- (void)toggleLogin:(id)s
{
    SMAppService *svc = agent_service();
    NSError *err = nil;
    NSString *why = nil;
    (void)s;
    [[NSUserDefaults standardUserDefaults] setBool:YES forKey:PREF_LOGIN_CHOSEN];
    if (agent_on() || svc.status == SMAppServiceStatusRequiresApproval) {
        NSAlert *a = [[NSAlert alloc] init];
        a.messageText = @"Disattivare l'avvio al login?";
        a.informativeText = self.agent
            ? @"Il server si chiude adesso e non ripartirà al login. Per riaprirlo: Applicazioni > remmacc Server."
            : @"Il server non ripartirà al login. Per riaprirlo: Applicazioni > remmacc Server.";
        [a addButtonWithTitle:@"Disattiva"];
        [a addButtonWithTitle:@"Annulla"];
        if ([self runAlert:a] != NSAlertFirstButtonReturn) return;
        rlog("login agent turned off from the menu");
        if (![svc unregisterAndReturnError:&err]) rlog("login agent: unregister failed: %s", err.localizedDescription.UTF8String);
        return;      /* as the agent, launchd ends this process now */
    }
    if (!agent_turn_on(&why)) {
        NSAlert *a = [[NSAlert alloc] init];
        a.messageText = @"Avvio al login non attivato";
        a.informativeText = [NSString stringWithFormat:@"%@. Fino ad allora il server resta aperto così.", why];
        [self runAlert:a];
        if (agent_service().status == SMAppServiceStatusRequiresApproval) [SMAppService openSystemSettingsLoginItems];
        return;
    }
    (void)err;
    rlog("login agent turned on from the menu: handing over to it");
    [NSApp terminate:nil];   /* the agent starts now and takes the port once this instance is gone */
}

- (void)openLog:(id)s
{
    NSString *log = [NSHomeDirectory() stringByAppendingPathComponent:@"Library/Logs/remmaccd.log"];
    (void)s;
    [[NSWorkspace sharedWorkspace] openURL:[NSURL fileURLWithPath:log]];
}

- (void)about:(id)s
{
    char fp[24];
    NSAlert *a = [[NSAlert alloc] init];
    NSDictionary *info = [NSBundle mainBundle].infoDictionary;
    (void)s;
    rd_fingerprint(fp);
    a.messageText = k_name;
    a.informativeText = [NSString stringWithFormat:
        @"Versione %@ (%@)\nIl server di remmacc: video, tastiera e mouse, appunti, audio e trasferimento file "
        @"verso il client Windows remmacc.\n\nPorta %d · chiave del server %s · PC abbinati: %d\n%@\n\n"
        @"Log: ~/Library/Logs/remmaccd.log",
        info[@"CFBundleShortVersionString"] ?: @"?", info[@"CFBundleVersion"] ?: @"?", RMCP_PORT, fp,
        store_client_count(), [NSBundle mainBundle].bundlePath];
    [self runAlert:a];
}

- (void)quit:(id)s
{
    (void)s;
    rlog("quit from the menu");
    [NSApp terminate:nil];   /* a clean exit: launchd does not restart the agent */
}

@end

/* ---------- start ---------- */

int app_main(bool agent)
{
    @autoreleasepool {
        pthread_t th;
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];

        /* One instance. The login agent waits a little for an instance that is handing over to it. */
        for (int i = 0; agent && i < 80 && other_instances().count; i++)       /* the list updates on the run loop */
            [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:0.1]];
        if (other_instances().count) {
            rlog("%s: already running", agent ? "login agent" : "app");
            return 0;
        }

        /* Opened by hand: hand over to the login agent when it is on (or, the first time ever, turn
           it on); a stale registration is made again. Otherwise run here. */
        if (!agent) {
            SMAppService *svc = agent_service();
            bool chosen = [[NSUserDefaults standardUserDefaults] boolForKey:PREF_LOGIN_CHOSEN];
            NSString *why = nil;
            if (agent_on()) {
                if (launchctl_agent("kickstart") == 0 && agent_started()) {
                    rlog("app opened: the login agent runs the server");
                    return 0;
                }
                rlog("app opened: the login agent did not start: registering it again");
                if (agent_reregister(&why)) return 0;
                rlog("app opened: the login agent still does not start (%s): running here", why ? why.UTF8String : "no server");
            } else if (!chosen || svc.status == SMAppServiceStatusEnabled) {
                [[NSUserDefaults standardUserDefaults] setBool:YES forKey:PREF_LOGIN_CHOSEN];
                if (agent_turn_on(&why) && agent_started()) {
                    rlog("app opened: login agent on, handing over to it");
                    return 0;
                }
                if (svc.status == SMAppServiceStatusEnabled) {      /* registered, but launchd cannot spawn it */
                    rlog("app opened: the login agent did not start: registering it again");
                    if (agent_reregister(&why)) return 0;
                }
                rlog("app opened: login agent not on (%s): running here", why ? why.UTF8String : "it did not start");
            }
        }

        /* SIGTERM (build.sh before an update, launchd when the agent is turned off) is a clean exit:
           status 0, so launchd does not restart the agent. A crash still is restarted. */
        static dispatch_source_t term;
        signal(SIGTERM, SIG_IGN);
        term = dispatch_source_create(DISPATCH_SOURCE_TYPE_SIGNAL, SIGTERM, 0, dispatch_get_main_queue());
        dispatch_source_set_event_handler(term, ^{
            rlog("SIGTERM: closing");
            exit(0);
        });
        dispatch_resume(term);

        rlog("%s started (%s)", "remmacc Server", agent ? "login agent" : "opened by hand");
        g_app = [[RDApp alloc] init];
        g_app.agent = agent;
        NSApp.delegate = g_app;
        server_set_observer(status_changed);
        if (pthread_create(&th, NULL, server_thread, NULL) == 0) pthread_detach(th);
        [NSApp run];
        return 0;
    }
}
