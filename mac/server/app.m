/*
 * remmacc Server, the menu bar app (user, 2026-11-29): no Dock icon (LSUIElement), one icon in the
 * menu bar, with the state, the permissions, pairing, the paired PCs and the settings in its menu.
 * The server (server.c) runs on its own thread inside this process.
 *
 * How it starts (2026-11-30, docs/SERVER_SCHEDULE.md):
 *   - as its classic LaunchAgent (agent.m, ~/Library/LaunchAgents): at login when "Avvia al login"
 *     is on, at the start times of the menu, by `remmaccd start`; restarted by launchd after a
 *     crash, not after "Esci";
 *   - opened from Finder or by build.sh: it writes and loads the agent when needed, hands over to
 *     it and quits; if the agent's server does not appear, it runs the server itself.
 * Only one instance runs: a second one quits (the agent first waits a few seconds for an instance
 * that is handing over to it).
 *
 * The menu is rebuilt each time it opens; the icon follows the status (filled while a PC uses the
 * server). Permissions are read when the menu opens: Screen Recording (CGPreflightScreenCaptureAccess)
 * and Accessibility (AXIsProcessTrusted); macOS offers no way to read the audio one.
 */
#import <Cocoa/Cocoa.h>
#import <ApplicationServices/ApplicationServices.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include "remmaccd.h"
#include "audio.h"

#define PANE_SCREEN @"x-apple.systempreferences:com.apple.preference.security?Privacy_ScreenCapture"
#define PANE_AX     @"x-apple.systempreferences:com.apple.preference.security?Privacy_Accessibility"
#define MAX_MENU_CLIENTS 32

extern char **environ;

static NSString *const k_name = @"remmacc Server";

/* Another server of this user is running (the agent or an app opened by hand). */
static bool other_server(void)
{
    int pids[4];
    return rd_server_pids(pids, 4) > 0;
}

/* The agent's server appeared (within 4 s) after a kickstart. */
static bool agent_started(void)
{
    for (int i = 0; i < 40; i++) {
        if (other_server()) return true;
        usleep(100000);
    }
    return false;
}

static NSString *hhmm(int m) { return [NSString stringWithFormat:@"%02d:%02d", m / 60, m % 60]; }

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
    int times[RD_MAX_START_TIMES], ntimes = rd_start_times(times);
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
    it.state = rd_login_on() ? NSControlStateValueOn : NSControlStateValueOff;
    {   /* start times: at most RD_MAX_START_TIMES, every day; a running server is left alone */
        NSMutableArray *list = [NSMutableArray array];
        NSMenuItem *add;
        for (int i = 0; i < ntimes; i++) [list addObject:hhmm(times[i])];
        it = [self add:ntimes ? [NSString stringWithFormat:@"Orari di avvio: %@", [list componentsJoinedByString:@", "]]
                              : @"Orari di avvio: nessuno" action:NULL];
        it.enabled = YES;
        it.submenu = [[NSMenu alloc] initWithTitle:@"Orari di avvio"];
        it.submenu.autoenablesItems = NO;
        for (int i = 0; i < ntimes; i++) {
            NSMenuItem *t = [[NSMenuItem alloc] initWithTitle:[NSString stringWithFormat:@"Ogni giorno alle %@", hhmm(times[i])]
                                                       action:NULL keyEquivalent:@""];
            NSMenuItem *rm = [[NSMenuItem alloc] initWithTitle:@"Rimuovi" action:@selector(removeTime:) keyEquivalent:@""];
            rm.target = self;
            rm.tag = times[i];
            t.submenu = [[NSMenu alloc] initWithTitle:hhmm(times[i])];
            [t.submenu addItem:rm];
            [it.submenu addItem:t];
        }
        if (ntimes) [it.submenu addItem:[NSMenuItem separatorItem]];
        add = [[NSMenuItem alloc] initWithTitle:@"Aggiungi un orario…" action:@selector(addTime:) keyEquivalent:@""];
        add.target = self;
        add.enabled = ntimes < RD_MAX_START_TIMES;
        if (!add.enabled) add.title = [NSString stringWithFormat:@"Aggiungi un orario… (al massimo %d)", RD_MAX_START_TIMES];
        [it.submenu addItem:add];
        add = [[NSMenuItem alloc] initWithTitle:@"Se il server è già acceso, non succede nulla." action:NULL keyEquivalent:@""];
        add.enabled = NO;
        [it.submenu addItem:add];
    }
    if (!agent_loaded(RD_AGENT_LABEL)) {
        it = [self add:@"Avvio automatico non attivo in macOS…" action:@selector(openLoginItems:)];
        it.toolTip = @"launchd non ha caricato l'agente di remmacc Server: controlla Impostazioni di Sistema > "
                     @"Generali > Elementi login (Consenti in background), poi riapri l'app.";
    }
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

/* Only the agent's file changes (RunAtLoad counts at the next login): the server keeps running. */
- (void)toggleLogin:(id)s
{
    (void)s;
    rd_set_login(!rd_login_on());
    rlog("start at login turned %s from the menu", rd_login_on() ? "on" : "off");
    agent_ensure_loaded();
}

- (void)addTime:(id)s
{
    int times[RD_MAX_START_TIMES], n = rd_start_times(times), m;
    NSAlert *a = [[NSAlert alloc] init];
    NSDatePicker *dp = [[NSDatePicker alloc] initWithFrame:NSMakeRect(0, 0, 100, 27)];
    NSDateComponents *c;
    (void)s;
    if (n >= RD_MAX_START_TIMES) return;
    dp.datePickerStyle = NSDatePickerStyleTextFieldAndStepper;
    dp.datePickerElements = NSDatePickerElementFlagHourMinute;
    dp.dateValue = [NSDate date];
    [dp sizeToFit];
    a.messageText = @"Nuovo orario di avvio";
    a.informativeText = @"Ogni giorno a quest'ora il server si avvia, se non è già acceso. Per fermarlo: Esci, "
                        @"oppure remmaccd stop dal Terminale.";
    a.accessoryView = dp;
    [a addButtonWithTitle:@"Aggiungi"];
    [a addButtonWithTitle:@"Annulla"];
    if ([self runAlert:a] != NSAlertFirstButtonReturn) return;
    c = [[NSCalendar currentCalendar] components:NSCalendarUnitHour | NSCalendarUnitMinute fromDate:dp.dateValue];
    m = (int)c.hour * 60 + (int)c.minute;
    for (int i = 0; i < n; i++) if (times[i] == m) return;      /* already there */
    times[n++] = m;
    rd_set_start_times(times, n);
    rlog("start time %02d:%02d added from the menu", m / 60, m % 60);
    agent_ensure_loaded();
}

- (void)removeTime:(NSMenuItem *)s
{
    int times[RD_MAX_START_TIMES], n = rd_start_times(times), k = 0;
    for (int i = 0; i < n; i++) if (times[i] != (int)s.tag) times[k++] = times[i];
    rd_set_start_times(times, k);
    rlog("start time %02d:%02d removed from the menu", (int)s.tag / 60, (int)s.tag % 60);
    agent_ensure_loaded();
}

- (void)openLoginItems:(id)s
{
    (void)s;
    [[NSWorkspace sharedWorkspace] openURL:[NSURL URLWithString:@"x-apple.systempreferences:com.apple.LoginItems-Settings.extension"]];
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

        /* One instance. The agent waits a little for an instance that is handing over to it. */
        for (int i = 0; agent && i < 80 && other_server(); i++) usleep(100000);
        if (other_server()) {
            rlog("%s: already running", agent ? "login agent" : "app");
            return 0;
        }

        /* Opened by hand: the agent written and loaded when needed, then the server handed over to
           it (launchd then restarts it after a crash). If it does not appear, run here. */
        if (!agent) {
            if (agent_loaded(RD_OLD_AGENT_LABEL)) {          /* the SMAppService agent of 2026-11-29 */
                agent_ctl("bootout", RD_OLD_AGENT_LABEL);
                rlog("app opened: the old login agent (%s) taken out of launchd", RD_OLD_AGENT_LABEL);
            }
            if (agent_ensure_loaded() && agent_ctl("kickstart", RD_AGENT_LABEL) == 0 && agent_started()) {
                rlog("app opened: the agent runs the server");
                return 0;
            }
            rlog("app opened: the agent's server did not appear: running here");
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
