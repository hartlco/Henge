// Henge Helper: the menu bar app inside macOS on a Henge virtual Mac. It shows the iPad's temperature (the Mac shows
// the iPad's battery as its own) and what the emulation is doing, the Mac's System Integrity Protection state (on,
// filesystem protections off, or off — a mark on the iPad glyph and a line in the menu), keeps the clipboard in step with the device (text, rich text, links and images), keeps
// the shared folder mounted, turns Henge's macOS tweaks on and off, asks Henge to pause the Mac (on request, or
// offered when the iPad runs hot), and shuts macOS down when the iPad's Shut Down asks. It talks to host/share.c at 10.0.2.4, which only exists inside Henge, and updates
// itself when the Henge app brings a newer version. Installed by "curl -s http://10.0.2.4/.henge/install | sh".
#import <AppKit/AppKit.h>
#import "guest-sleep.h"
#import "guest-preview.h"
#import "guest-photo-disk.h"
#import "guest-request.h"
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#include <unistd.h>

// The kernel's active SIP configuration (bsd/sys/csr.h's csr_config_t), the same call csrutil reads it with.
extern int csr_get_active_config(uint32_t *config);

#define CLIP_ITEMS "application/x-henge-clipboard"
#define CLIP_MAX (15 * 1024 * 1024) /* the server takes 16 MB */

// ---- the clipboard as items (host/share.h: type, NUL, length, NUL, bytes) ----

static void addItem(NSMutableData *items, const char *type, NSData *data) {
    char head[48];
    int n = snprintf(head, sizeof head, "%s%c%lu%c", type, 0, (unsigned long)data.length, 0);
    [items appendBytes:head length:(NSUInteger)n];
    [items appendData:data];
}

static NSDictionary<NSString *, NSData *> *parseItems(NSData *items) {
    NSMutableDictionary *out = [NSMutableDictionary dictionary];
    const char *p = items.bytes, *end = p + items.length;
    while (p < end) {
        const char *nul = memchr(p, 0, (size_t)(end - p));
        if (!nul) return nil;
        const char *num = nul + 1, *nul2 = num < end ? memchr(num, 0, (size_t)(end - num)) : NULL;
        if (!nul2) return nil;
        unsigned long len = strtoul(num, NULL, 10);
        const char *data = nul2 + 1;
        if (len > (unsigned long)(end - data)) return nil;
        out[[[NSString alloc] initWithBytes:p length:(NSUInteger)(nul - p) encoding:NSUTF8StringEncoding]] =
            [NSData dataWithBytes:data length:len];
        p = data + len;
    }
    return out;
}

// MB as the menu shows it.
static NSString *sizeText(NSInteger mb) {
    return mb >= 1024 ? [NSString stringWithFormat:@"%.1f GB", mb / 1024.0] : [NSString stringWithFormat:@"%ld MB", (long)mb];
}

// ---- shutting down ----

/* Shut Down on the iPad: macOS shuts down as from its Apple menu, without asking first. Apps quit as usual, so one with
   unsaved changes still asks, and one can stop it. loginwindow's own event (Apple QA1134), which takes no permission. */
static void shutDown(void) {
    ProcessSerialNumber loginwindow = {0, 1}; /* kSystemProcess */
    AEAddressDesc target;
    AppleEvent event, reply = {typeNull, NULL};
    OSStatus err = AECreateDesc(typeProcessSerialNumber, &loginwindow, sizeof loginwindow, &target);
    if (!err) {
        err = AECreateAppleEvent(kCoreEventClass, kAEShutDown, &target, kAutoGenerateReturnID, kAnyTransactionID, &event);
        AEDisposeDesc(&target);
    }
    if (!err) {
        err = AESendMessage(&event, &reply, kAENoReply, kAEDefaultTimeout);
        AEDisposeDesc(&event);
    }
    NSLog(@"Henge asked to shut down: %d", (int)err);
}

// ---- the app ----

@interface Helper : NSObject <NSApplicationDelegate, NSMenuDelegate>
@property(strong) NSStatusItem *item;
@property(strong) HengePreviews *previews;
@property(strong) HengeTextRecognition *recognition;
@property(strong) NSDictionary *status;
@property(strong) NSDate *statusAt, *syncedAt;
@property NSInteger lastChange;
@property BOOL audioSaving, audioKnown, quietOn, quietKnown, busy;
@property BOOL checkingServices;
@property BOOL openingPhotoDisk;
@property BOOL sipKnown;      /* csr_get_active_config answered */
@property uint32_t sipConfig; /* ...with this (0: SIP fully on) */
@property NSInteger downloadedMB; /* macOS updates downloaded and kept, -1 unknown */
@property BOOL mlGPU; /* the CoreML MLE5Engine feature flag is off (see toggleMLGPU:) */
@property(weak) NSMenuItem *quietItem, *removeItem; /* in the open menu, updated when their state comes in */
@property(weak) NSMenuItem *jitItem, *busyItem;    /* ...and these when the fresh status comes in */
@property(copy) NSString *shownMark;               /* what the menu bar mark shows now, to redraw it only on a change */
@property NSString *alertedHeat;
@end

static NSString *const SyncKey = @"SyncClipboard";
static NSString *const QuietOfferedKey = @"QuietMacOffered";

@implementation Helper

- (void)applicationDidFinishLaunching:(NSNotification *)note {
    (void)note;
    [NSUserDefaults.standardUserDefaults registerDefaults:@{SyncKey : @YES}];
    self.downloadedMB = -1;
    [self refreshSIP];
    self.lastChange = NSPasteboard.generalPasteboard.changeCount;
    self.item = [NSStatusBar.systemStatusBar statusItemWithLength:NSVariableStatusItemLength];
    self.item.menu = [NSMenu new];
    self.item.menu.delegate = self;
    self.item.menu.autoenablesItems = NO; // each item says itself whether it can be used now
    [self showStatus];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ [self followStatus]; });
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{ [self followDeviceClipboard]; });
    [NSTimer scheduledTimerWithTimeInterval:1 repeats:YES block:^(NSTimer *t) { (void)t; [self sendClipboard]; }];
    [NSTimer scheduledTimerWithTimeInterval:30 repeats:YES block:^(NSTimer *t) { (void)t; [self keepMounted]; [self showStatus]; }];
    [NSTimer scheduledTimerWithTimeInterval:60 repeats:YES block:^(NSTimer *t) { (void)t; [self checkForUpdate]; }];
    [self keepMounted];
    [self refreshAudio];
    [self refreshQuiet];
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self checkForUpdate]; });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 20 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self offerQuietOnce]; });
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 30 * NSEC_PER_SEC), dispatch_get_main_queue(), ^{ [self offerAudioOffOnce]; });
}

// ---- status ----

// Include current guest memory figures on the existing status poll, without a new timer.
static NSString *statusPath(unsigned long seq) {
    NSString *path = [NSString stringWithFormat:@"/.henge/status?since=%lu", seq];
    int pressure = 0;
    struct xsw_usage swap = {0};
    size_t ps = sizeof pressure, ss = sizeof swap;
    if (sysctlbyname("kern.memorystatus_vm_pressure_level", &pressure, &ps, NULL, 0) ||
        sysctlbyname("vm.swapusage", &swap, &ss, NULL, 0) || ps != sizeof pressure || ss != sizeof swap) return path;
    return [path stringByAppendingFormat:@"&memory=%d,%llu", pressure, (unsigned long long)(swap.xsu_used >> 20)];
}

- (void)followStatus {
    unsigned long seq = 0;
    NSString *shutDownDone = nil; /* the iPad's request, once acted on */
    NSNumber *checked = nil;
    for (;;) @autoreleasepool {
        int status = 0;
        unsigned long now = seq;
        NSData *body = request(@"GET", statusPath(seq), nil, nil, &status, &now);
        if (!body) {
            sleep(5);
            continue;
        }
        seq = now;
        NSDictionary *json = status == 200 ? [NSJSONSerialization JSONObjectWithData:body options:0 error:NULL] : nil;
        // Here, not on the main queue, which an open alert holds up. Shown while the iPad waits for the Mac to end.
        NSString *shut = [json isKindOfClass:NSDictionary.class] ? json[@"shutDown"] : nil;
        if ([shut isKindOfClass:NSString.class] && shut.length && ![shut isEqual:shutDownDone]) {
            shutDownDone = shut;
            shutDown();
        }
        if (![json isKindOfClass:NSDictionary.class]) { // no change in 25 s: Henge is there all the same
            dispatch_async(dispatch_get_main_queue(), ^{
                if (self.status) self.statusAt = [NSDate date];
            });
            continue;
        }
        NSNumber *check = json[@"sleepCheck"];
        if (!shut && [check isKindOfClass:NSNumber.class] && ![check isEqual:checked]) {
            checked = check;
            NSString *result = checkSleepAssertions();
            NSString *path = [NSString stringWithFormat:@"/.henge/sleep?id=%llu&result=%@", check.unsignedLongLongValue, result];
            int reply = 0;
            NSTimeInterval start = NSProcessInfo.processInfo.systemUptime;
            request(@"POST", path, nil, nil, &reply, NULL);
            // Only a live, one-shot request can authorize sleep. The second check before a save never does.
            if (reply == 200 && [result isEqual:@"clear"] && NSProcessInfo.processInfo.systemUptime - start < 5)
                requestMacSleep();
        }
        dispatch_async(dispatch_get_main_queue(), ^{
            self.status = json;
            self.statusAt = [NSDate date];
            [self showStatus];
            [self offerPauseIfHot];
        });
    }
}

- (BOOL)connected { return self.statusAt && -self.statusAt.timeIntervalSinceNow < 90; }

// ---- System Integrity Protection (docs/sip-off.md) ----

- (void)refreshSIP {
    uint32_t config = 0;
    self.sipKnown = csr_get_active_config(&config) == 0;
    self.sipConfig = config;
}

// nil when SIP is in its standard configuration; yellow when only filesystem protections are off; red otherwise.
- (NSColor *)sipMarkColor {
    if (!self.sipKnown || self.sipConfig == 0) return nil;
    return (self.sipConfig & ~(uint32_t)0x10) == 0x2 ? NSColor.systemYellowColor : NSColor.systemRedColor;
}

// The menu's line. The kernel strips the AppleInternal bit, so a full `csrutil disable` reads 0x6f here.
- (NSString *)sipLabel {
    if (!self.sipKnown) return nil;
    uint32_t c = self.sipConfig & ~(uint32_t)0x10;
    if (c == 0) return @"System Integrity Protection: on";
    if (c == 0x6f) return @"System Integrity Protection: off";
    if (c == 0x2) return @"System Integrity Protection: filesystem protections off";
    return [NSString stringWithFormat:@"System Integrity Protection: custom (0x%x)", c];
}

// What the tooltip adds when SIP is not plain on.
- (NSString *)sipTrailer {
    if (!self.sipKnown || self.sipConfig == 0) return @"";
    return (self.sipConfig & ~(uint32_t)0x10) == 0x2 ? @", SIP: filesystem protections off" : @", SIP: off";
}

// The iPad glyph with a state dot in its corner: the menu bar shows SIP at a glance.
- (NSImage *)badged:(NSImage *)image dot:(NSColor *)color {
    return [NSImage imageWithSize:image.size flipped:NO drawingHandler:^BOOL(NSRect rect) {
        [image drawInRect:rect];
        NSRect dot = NSMakeRect(rect.size.width - 6.0, 1.0, 5.5, 5.5);
        [color setFill];
        [[NSBezierPath bezierPathWithOvalInRect:dot] fill];
        return YES;
    }];
}

// ---- background services (the debloat that the SIP switch makes possible) ----
// Launchd jobs a Henge Mac spends background CPU on, named as the guest's own launchd folders name them. "Off" is
// launchctl disable + bootout; the disable persists across restarts while SIP is off (Henge's System Integrity
// Protection setting), and bootstrap loads the job again when it is turned back on.
//
// The list is data. Each group names its jobs by plist name (the label, for all but a few), and the helper looks for
// each one in this macOS's launchd folders: a daemon goes to the system domain, an agent to the user's gui domain, and
// a job this release doesn't have is skipped, so one helper works from Ventura to macOS 27. A group with nothing to
// change on this Mac isn't shown. "root" is a pair of commands (off, on) the group also runs as root.
// "rev" goes up when a group gains jobs: a group turned off under an older rev shows as on again, so one
// click turns off the new jobs too (Restore still turns back on everything the group ever turned off).
// "optIn" groups weaken the Mac's protection: Reduce Background Work leaves them alone, and they say so when asked.
// What each one costs, from the iPad logs, is in docs/sip-off.md.

static NSArray<NSArray<NSString *> *> *serviceJobFolders(void) {
    return @[ @[ @"system", @"/System/Library/LaunchDaemons" ], @[ @"gui", @"/System/Library/LaunchAgents" ],
              /* XProtect's and MRT's jobs live outside the sealed system volume, where their updates can reach them */
              @[ @"system", @"/Library/Apple/System/Library/LaunchDaemons" ], @[ @"gui", @"/Library/Apple/System/Library/LaunchAgents" ] ];
}

static NSArray<NSDictionary *> *serviceGroupList(void) {
    return @[
        @{ @"key": @"accessory", @"title": @"Accessory Updates",
           @"jobs": @[ @"com.apple.accessoryupdaterd" ],
           @"note": @"Firmware update checks for accessories. On a cold boot this starts most of the CPU the Mac spends in its first minutes." },
        @{ @"key": @"media", @"title": @"Media Analysis",
           @"jobs": @[ @"com.apple.photoanalysisd", @"com.apple.mediaanalysisd" ],
           @"note": @"Photo and video analysis for Memories, People and search suggestions." },
        @{ @"key": @"siri", @"title": @"Siri",
           @"jobs": @[ @"com.apple.siriknowledged", @"com.apple.sirittsd", @"com.apple.siriinferenced" ],
           @"note": @"Siri's background indexing and model training." },
        @{ @"key": @"chronod", @"title": @"Widgets (chronod)",
           @"jobs": @[ @"com.apple.chronod" ],
           @"note": @"The widget and clock daemon that keeps widgets refreshed." },
        // SoftwareUpdateNotificationManager kept ~2% of a CPU busy all session once softwareupdated was off
        // (iPad log, build 209): it goes with it.
        @{ @"key": @"update", @"title": @"Update Checks", @"rev": @2,
           @"jobs": @[ @"com.apple.softwareupdated", @"com.apple.SoftwareUpdateNotificationManager" ],
           @"note": @"macOS update checks and update notifications. Quiet Mac already stops the downloads; this stops the checks themselves. macOS may look again when System Settings is opened." },
        @{ @"key": @"analytics", @"title": @"Analytics",
           @"jobs": @[ @"com.apple.analyticsd", @"com.apple.rtcreportingd" ],
           @"note": @"Apple's usage and telemetry reporting." },
        // The second round (issue #17): what a fresh install pays for after Setup Assistant.
        @{ @"key": @"spotlight", @"title": @"Spotlight Indexing",
           @"jobs": @[ @"com.apple.spotlightknowledged", @"com.apple.spotlightknowledged.importer", @"com.apple.spotlightknowledged.updater" ],
           // -a takes in every mounted volume, the shared folder too, which mdutil can't index ("unknown indexing state"):
           // the start-up disk's own state says whether it took.
           @"root": @[ @"/usr/bin/mdutil -a -i off; /usr/bin/mdutil -s / | /usr/bin/grep -q 'Indexing disabled'",
                      @"/usr/bin/mdutil -a -i on; /usr/bin/mdutil -s / | /usr/bin/grep -q 'Indexing enabled'" ],
           @"note": @"Spotlight's index of the Mac's files. A new Mac spends minutes of CPU building it, and large file changes start it again. With it off, Spotlight still finds apps and settings, but Spotlight and Finder search no longer find files. Turning it back on rebuilds the index, which takes a while." },
        @{ @"key": @"timemachine", @"title": @"Time Machine",
           @"jobs": @[ @"com.apple.backupd-helper", @"com.apple.backupd", @"com.apple.TMHelperAgent" ],
           @"note": @"Time Machine's scheduler, backups and local snapshots. With it off, no Time Machine backups are made." },
        @{ @"key": @"diagnostics", @"title": @"Crash Reports and Diagnostics",
           @"jobs": @[ @"com.apple.ReportCrash", @"com.apple.ReportCrash.Root", @"com.apple.ReportPanic", @"com.apple.ReportMemoryException",
                       @"com.apple.spindump", @"com.apple.spindump_agent", @"com.apple.tailspind", @"com.apple.systemstats.microstackshot_periodic",
                       @"com.apple.osanalytics.osanalyticshelper", @"com.apple.SubmitDiagInfo" ],
           @"note": @"Crash and hang reports, the kernel trace macOS keeps for them (tailspin), and their daily processing. Each report stops the Mac to sample every process, which the emulated CPUs pay for most when the Mac is already slow. With it off, crashes leave no report." },
        // idleassetsd (rev 2, issue #19) fetched the aerial catalogue after each login in the lab.
        @{ @"key": @"assets", @"title": @"Asset Downloads", @"rev": @2,
           @"jobs": @[ @"com.apple.mobileassetd", @"com.apple.idleassetsd" ],
           @"note": @"mobileassetd, which checks for and downloads the extras macOS fetches on demand: fonts, voices, dictionaries, language and machine-learning models, and idleassetsd, which downloads the aerial wallpapers and screen savers. With them off, an extra or an aerial that isn't on the Mac can't be downloaded." },
        @{ @"key": @"duet", @"title": @"Suggestions and Usage Learning",
           @"jobs": @[ @"com.apple.duetexpertd", @"com.apple.BiomeAgent", @"com.apple.biomesyncd", @"com.apple.proactiveeventtrackerd",
                       @"com.apple.knowledge-agent", @"com.apple.suggestd", @"com.apple.parsecd", @"com.apple.parsec-fbf" ],
           @"note": @"Siri Suggestions, app predictions and web suggestions in Spotlight and Safari, and the usage history macOS learns them from (Duet, Biome)." },
        @{ @"key": @"intelligence", @"title": @"Apple Intelligence",
           @"jobs": @[ @"com.apple.intelligenceplatformd", @"com.apple.intelligencecontextd", @"com.apple.intelligenceflowd",
                       @"com.apple.intelligencetasksd", @"com.apple.generativeexperiencesd", @"com.apple.GenerativeFunctions.agentstored",
                       @"com.apple.visualintelligenced", @"com.apple.privatecloudcomputed", @"com.apple.knowledgeconstructiond",
                       @"com.apple.modelmanagerd", @"com.apple.modelcatalogd", @"com.apple.ModelCatalogAgent" ],
           @"note": @"Apple Intelligence's background services: its knowledge index, models and model downloads. Apple Intelligence doesn't run on a virtual Mac, but these still do." },
        // The third round (issue #19): what still reaches the internet from a trimmed Mac, each packet waking the iPad's
        // Wi-Fi. Measured by process in the lab; AirDrop, Handoff and AirPlay (sharingd, rapportd) only send Bonjour,
        // which never leaves the iPad, so they stay. So do push and iCloud (apsd, cloudd, identityservicesd and the
        // rest): with them off, heard, financed, voicebankingd and StatusKitAgent retried in a loop, 1.2 to 3.7 CPUs.
        @{ @"key": @"promotions", @"title": @"Ads and Promotions",
           @"jobs": @[ @"com.apple.ap.promotedcontentd", @"com.apple.ap.adprivacyd", @"com.apple.amsengagementd", @"com.apple.tipsd" ],
           @"note": @"Apple's ads in the App Store, News and Stocks and the attribution that measures them, App Store and Apple Music offers, and the Tips app's tips. They fetch from Apple after each login." },
        @{ @"key": @"periodic", @"title": @"Periodic Maintenance",
           @"jobs": @[ @"com.apple.periodic-daily", @"com.apple.periodic-weekly", @"com.apple.periodic-monthly" ],
           @"note": @"The daily, weekly and monthly maintenance scripts: log rotation and cleanup." },
        // Gatekeeper itself stays: from Sequoia on, spctl --global-disable must be confirmed in System Settings, and the
        // old LSQuarantine preference no longer keeps downloads from being marked (lab, 24G90).
        @{ @"key": @"xprotect", @"title": @"Malware Scans (XProtect)", @"optIn": @YES,
           @"jobs": @[ @"com.apple.XProtect.daemon.scan", @"com.apple.XProtect.daemon.scan.startup", @"com.apple.XProtect.agent.scan",
                       @"com.apple.XProtect.agent.scan.startup", @"com.apple.MRTd", @"com.apple.MRTa" ],
           @"note": @"XProtect's malware scans, at startup and in the background, and Apple's Malware Removal Tool." },
    ];
}

// The groups this macOS has something of, each with "found": @[domain kind, plist, label] for every job it has, the
// label as the plist itself gives it.
static NSArray<NSDictionary *> *serviceGroups(void) {
    static NSArray *groups;
    if (!groups) {
        NSMutableArray *out = [NSMutableArray array];
        for (NSDictionary *g in serviceGroupList()) {
            NSMutableArray *found = [NSMutableArray array];
            for (NSString *name in g[@"jobs"])
                for (NSArray<NSString *> *folder in serviceJobFolders()) {
                    NSString *plist = [NSString stringWithFormat:@"%@/%@.plist", folder[1], name];
                    if (![NSFileManager.defaultManager fileExistsAtPath:plist]) continue;
                    // launchctl takes the job's own label, which a few plists don't share with their file name
                    // (networkserviceproxy-osx.plist is com.apple.networkserviceproxy)
                    NSString *label = [NSDictionary dictionaryWithContentsOfFile:plist][@"Label"];
                    [found addObject:@[ folder[0], plist, [label isKindOfClass:NSString.class] && label.length ? label : name ]];
                }
            if (!found.count && !g[@"root"]) continue;
            NSMutableDictionary *m = [g mutableCopy];
            m[@"found"] = found;
            [out addObject:m];
        }
        groups = out;
    }
    return groups;
}

static NSString *serviceDefaultsKey(NSString *key) { return [@"HengeServiceOff_" stringByAppendingString:key]; }
static NSString *serviceRevKey(NSString *key) { return [@"HengeServiceRev_" stringByAppendingString:key]; }
static NSInteger serviceRev(NSDictionary *group) { return [group[@"rev"] integerValue] ?: 1; }
static BOOL serviceOptIn(NSDictionary *group) { return [group[@"optIn"] boolValue]; }

// Turned off by this menu, under any rev: something Restore puts back.
static BOOL serviceTurnedOff(NSDictionary *group) { return [NSUserDefaults.standardUserDefaults boolForKey:serviceDefaultsKey(group[@"key"])]; }

// Off, as the menu shows it: turned off, and under the group's current job list.
static BOOL serviceOff(NSDictionary *group) {
    NSUserDefaults *d = NSUserDefaults.standardUserDefaults;
    NSInteger rev = [d integerForKey:serviceRevKey(group[@"key"])] ?: 1; /* helpers before revs stored none */
    return serviceTurnedOff(group) && rev >= serviceRev(group);
}

static void setServiceOff(NSDictionary *group, BOOL off) {
    NSUserDefaults *d = NSUserDefaults.standardUserDefaults;
    [d setBool:off forKey:serviceDefaultsKey(group[@"key"])];
    if (off) [d setInteger:serviceRev(group) forKey:serviceRevKey(group[@"key"])];
    else [d removeObjectForKey:serviceRevKey(group[@"key"])];
}

// One group as a root shell command: enable/bootstrap or disable/bootout each of its jobs, then its own commands. It
// prints "henge-ok KEY" when every step took, so one prompt can change many groups and still tell which ones did.
static NSString *serviceScript(NSDictionary *group, BOOL on) {
    NSString *gui = [NSString stringWithFormat:@"gui/%u", getuid()];
    NSMutableArray *steps = [NSMutableArray arrayWithObject:@"r=0"];
    for (NSArray<NSString *> *job in group[@"found"]) {
        NSString *domain = [job[0] isEqual:@"system"] ? @"system" : gui, *plist = job[1], *label = job[2];
        if (on) /* bootstrap fails harmlessly when the job is loaded already */
            [steps addObject:[NSString stringWithFormat:@"/bin/launchctl enable %@/%@ || r=1; /bin/launchctl bootstrap %@ '%@' 2>/dev/null",
                                                        domain, label, domain, plist]];
        else /* bootout fails harmlessly when the job isn't running */
            [steps addObject:[NSString stringWithFormat:@"/bin/launchctl disable %@/%@ || r=1; /bin/launchctl bootout %@/%@ 2>/dev/null",
                                                        domain, label, domain, label]];
    }
    NSArray *root = group[@"root"];
    if (root) [steps addObject:[NSString stringWithFormat:@"{ %@; } >/dev/null 2>&1 || r=1", root[on ? 1 : 0]]];
    [steps addObject:[NSString stringWithFormat:@"if [ $r = 0 ]; then echo 'henge-ok %@'; fi", group[@"key"]]];
    return [NSString stringWithFormat:@"{ %@; }", [steps componentsJoinedByString:@"; "]];
}

// The launchctl calls work once SIP lets go: anything non-zero (Off, or Filesystem protections off).
- (BOOL)serviceAllowed { return self.sipKnown && self.sipConfig != 0; }

// The groups off (or back on) with one password prompt; each one that took is remembered as such.
- (void)setServices:(NSArray<NSDictionary *> *)groups off:(BOOL)off prompt:(NSString *)prompt {
    NSMutableArray *parts = [NSMutableArray array];
    for (NSDictionary *g in groups) [parts addObject:serviceScript(g, !off)];
    [parts addObject:@"exit 0"]; /* each group says itself whether it took */
    [self asAdmin:[parts componentsJoinedByString:@"; "] prompt:prompt result:^(BOOL ok, BOOL cancelled, NSString *output) {
        if (cancelled) return;
        // do shell script hands the output back with carriage returns
        NSSet *took = [NSSet setWithArray:[output componentsSeparatedByCharactersInSet:NSCharacterSet.newlineCharacterSet]];
        NSMutableArray *failed = [NSMutableArray array];
        for (NSDictionary *g in groups) {
            if (ok && [took containsObject:[@"henge-ok " stringByAppendingString:g[@"key"]]]) {
                setServiceOff(g, off);
            } else {
                [failed addObject:g[@"title"]];
            }
        }
        if (!failed.count) return;
        NSString *what = failed.count == groups.count ? @"Nothing was changed"
                                                      : [NSString stringWithFormat:@"Not changed: %@", [failed componentsJoinedByString:@", "]];
        [self alert:what text:off ? @"launchctl refused it. If System Integrity Protection is still on for this Mac, set it to Off in Henge's settings and start the Mac again."
                                  : @"launchctl refused it. Try again in a moment."
            buttons:@[ @"OK" ]];
    }];
}

- (void)toggleService:(NSMenuItem *)sender {
    NSDictionary *group = sender.representedObject;
    BOOL turnOff = sender.state == NSControlStateValueOn; /* it is running: the click turns it off */
    BOOL risky = serviceOptIn(group) && turnOff;
    NSString *title = risky ? [NSString stringWithFormat:@"Turn Off %@? This makes the Mac less safe.", group[@"title"]]
                            : [NSString stringWithFormat:@"Turn %@ %@?", group[@"title"], turnOff ? @"Off" : @"Back On"];
    NSString *text = risky ? [NSString stringWithFormat:@"%@\n\nWith them off, nothing looks for known malware that is already on the Mac, and nothing "
                                                        @"removes it. Gatekeeper still checks an app from the internet the first time it opens. With "
                                                        @"System Integrity Protection off as well, malware that does get in can change macOS itself. "
                                                        @"Turn this off only if everything you install comes from sources you trust.\n\nThe scans stay "
                                                        @"off across restarts until you turn them back on here, or with Restore Background Services. "
                                                        @"Henge Helper asks for your password.",
                                                        group[@"note"]]
                   : turnOff ? [NSString stringWithFormat:@"%@\n\nThe job is disabled and stopped now, and stays off across restarts while SIP is off "
                                                          @"(Henge's System Integrity Protection setting). Henge Helper asks for your password.",
                                                          group[@"note"]]
                             : [NSString stringWithFormat:@"%@\n\nThe job is enabled and loaded again. Henge Helper asks for your password.",
                                                          group[@"note"]];
    if ([self alert:title text:text buttons:@[ risky ? @"Turn Off Anyway" : turnOff ? @"Turn Off" : @"Turn On", @"Cancel" ] critical:risky] !=
        NSAlertFirstButtonReturn)
        return;
    [self setServices:@[ group ] off:turnOff
               prompt:[NSString stringWithFormat:@"Henge Helper wants to turn %@ %@.", turnOff ? @"off" : @"on", group[@"title"]]];
}

// Everything but the opt-in groups off in one password prompt.
- (void)applyAllServices:(id)sender {
    (void)sender;
    NSMutableArray *groups = [NSMutableArray array], *titles = [NSMutableArray array], *left = [NSMutableArray array];
    for (NSDictionary *g in serviceGroups()) {
        if (serviceOptIn(g)) {
            [left addObject:g[@"title"]];
            continue;
        }
        [groups addObject:g];
        [titles addObject:g[@"title"]];
    }
    NSString *text = [NSString stringWithFormat:@"Turns off %@: the same as each item in this menu.%@ Henge Helper asks for your password.",
                                                [titles componentsJoinedByString:@", "],
                                                left.count ? [NSString stringWithFormat:@" %@ stays as it is: it makes the Mac less safe, so it has "
                                                                                        @"its own item.",
                                                                                        [left componentsJoinedByString:@" and "]]
                                                           : @""];
    if ([self alert:@"Reduce Background Work?" text:text buttons:@[ @"Turn All Off", @"Cancel" ]] != NSAlertFirstButtonReturn) return;
    [self setServices:groups off:YES prompt:@"Henge Helper wants to reduce the Mac's background work."];
}

// Everything this helper turned off, back on.
- (void)restoreServices:(id)sender {
    (void)sender;
    if ([self alert:@"Restore Background Services?" text:@"Enables and loads every service this menu turned off, and turns Spotlight indexing back on if it was turned off here. Henge Helper asks for your password."
             buttons:@[ @"Turn Back On", @"Cancel" ]] != NSAlertFirstButtonReturn) return;
    NSMutableArray *groups = [NSMutableArray array];
    for (NSDictionary *g in serviceGroups())
        if (serviceTurnedOff(g)) [groups addObject:g]; /* under any rev: enabling a job that was never disabled is harmless */
    [self setServices:groups off:NO prompt:@"Henge Helper wants to restore the Mac's background services."];
}

- (NSString *)heat { return [self.status[@"thermal"] isKindOfClass:NSString.class] ? self.status[@"thermal"] : @"nominal"; }

- (NSString *)heatLabel {
    NSString *h = self.heat;
    return [h isEqual:@"critical"] ? @"Very hot" : [h isEqual:@"serious"] ? @"Hot" : [h isEqual:@"fair"] ? @"Warm" : @"Normal";
}

- (void)showStatus {
    NSStatusBarButton *button = self.item.button;
    NSString *h = self.connected ? self.heat : @"nominal";
    // Hot: orange, very hot: red. The menu bar draws a template image in its own color, so the colored one is not one.
    // Hierarchical, not palette: one palette color fills the screen too, and the iPad becomes a solid block.
    NSColor *tint = [h isEqual:@"critical"] ? NSColor.systemRedColor : [h isEqual:@"serious"] ? NSColor.systemOrangeColor : nil;
    NSColor *sipMark = [self sipMarkColor]; // yellow: filesystem protections off, red: off or custom
    NSString *sip = [self sipTrailer];
    NSString *tip = self.connected ? [NSString stringWithFormat:@"Henge: iPad temperature %@%@", self.heatLabel.lowercaseString, sip]
                                   : [@"Henge" stringByAppendingString:sip];
    // Each new image redraws the menu bar in WindowServer: only when something shown changed.
    NSString *mark = [NSString stringWithFormat:@"%@|%@|%@", h, sipMark ? sipMark.description : @"-", tip];
    if (button.image && [mark isEqual:self.shownMark]) return;
    self.shownMark = mark;
    // Just a mark: the Mac shows the iPad's battery as its own, in its own battery menu.
    NSImage *image = [NSImage imageWithSystemSymbolName:@"ipad.landscape" accessibilityDescription:@"Henge"];
    if (image && (tint || sipMark)) { // with a dot the image shows its own colors: the glyph takes the menu bar's
        image = [image imageWithSymbolConfiguration:[NSImageSymbolConfiguration configurationWithHierarchicalColor:tint ?: NSColor.labelColor]];
        image.template = NO;
        if (sipMark) image = [self badged:image dot:sipMark];
    } else {
        image.template = YES;
    }
    button.image = image;
    button.imagePosition = image ? NSImageOnly : NSNoImage;
    button.title = image ? @"" : @"Henge";
    button.toolTip = tip;
}

// ---- the menu, built each time it opens ----

static NSMenuItem *info(NSString *title) {
    NSMenuItem *m = [[NSMenuItem alloc] initWithTitle:title action:nil keyEquivalent:@""];
    m.enabled = NO;
    return m;
}

- (NSMenuItem *)action:(NSString *)title selector:(SEL)selector on:(BOOL)on {
    NSMenuItem *m = [[NSMenuItem alloc] initWithTitle:title action:selector keyEquivalent:@""];
    m.target = self;
    m.state = on ? NSControlStateValueOn : NSControlStateValueOff;
    return m;
}

- (NSString *)jitLine {
    NSString *cpus = self.status[@"cpus"];
    NSString *mode = [cpus isEqual:@"efficiency"] ? @"on efficiency cores" : [cpus isEqual:@"pointer"] ? @"light use"
                   : [cpus isEqual:@"fast"] ? @"full speed" : nil;
    NSNumber *jit = self.status[@"jit"];
    return [NSString stringWithFormat:@"JIT: %@%@", [jit isKindOfClass:NSNumber.class] && !jit.boolValue ? @"off" : @"on",
                                      mode ? [NSString stringWithFormat:@", Mac CPUs %@", mode] : @""];
}

- (NSString *)busyLine {
    NSNumber *busy = self.status[@"busy"];
    return [busy isKindOfClass:NSNumber.class] ? [NSString stringWithFormat:@"Emulation: %.1f iPad cores busy", busy.doubleValue] : nil;
}

// "busy" and "cpus" change every few seconds and wake no one (host/share.c, status_key): read them while the menu opens.
- (void)refreshMenuStatus {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        int status = 0;
        NSData *body = request(@"GET", @"/.henge/status?since=0", nil, nil, &status, NULL);
        NSDictionary *json = status == 200 && body ? [NSJSONSerialization JSONObjectWithData:body options:0 error:NULL] : nil;
        if (![json isKindOfClass:NSDictionary.class]) return;
        dispatch_async(dispatch_get_main_queue(), ^{
            self.status = json;
            self.statusAt = [NSDate date];
            self.jitItem.title = [self jitLine];
            NSString *busy = [self busyLine];
            if (busy) self.busyItem.title = busy;
        });
    });
}

- (void)menuNeedsUpdate:(NSMenu *)menu {
    [menu removeAllItems];
    [self refreshSIP];
    if (self.connected) {
        [self refreshMenuStatus];
        [menu addItem:info([NSString stringWithFormat:@"iPad temperature: %@", self.heatLabel])];
        [menu addItem:NSMenuItem.separatorItem];
        NSString *henge = self.status[@"henge"];
        if ([henge isKindOfClass:NSString.class]) [menu addItem:info([NSString stringWithFormat:@"Henge %@", henge])];
        NSMenuItem *jit = info([self jitLine]);
        [menu addItem:jit];
        self.jitItem = jit;
        NSString *busy = [self busyLine];
        NSMenuItem *busyItem = busy ? info(busy) : nil;
        if (busyItem) [menu addItem:busyItem];
        self.busyItem = busyItem;
    } else {
        [menu addItem:info(@"Henge is not answering")];
    }
    NSString *sipLine = [self sipLabel];
    if (sipLine) [menu addItem:info(sipLine)];
    [menu addItem:NSMenuItem.separatorItem];
    BOOL sync = [NSUserDefaults.standardUserDefaults boolForKey:SyncKey];
    [menu addItem:[self action:@"Sync Clipboard with iPad" selector:@selector(toggleSync:) on:sync]];
    if (sync && self.syncedAt)
        [menu addItem:info([NSString stringWithFormat:@"Last synced %@", [NSDateFormatter localizedStringFromDate:self.syncedAt dateStyle:NSDateFormatterNoStyle timeStyle:NSDateFormatterShortStyle]])];
    [menu addItem:[self action:@"Open Shared Folder" selector:@selector(openFolder:) on:NO]];
    NSMenuItem *photos = [self action:self.openingPhotoDisk ? @"Opening Photo Import Disk…" : @"Open Photo Import Disk"
                             selector:@selector(openPhotoDisk:) on:NO];
    photos.enabled = !self.openingPhotoDisk;
    photos.toolTip = @"Open Henge Photos, a read-only view of Shared and added folders with file creation dates. Use it as your import source.";
    [menu addItem:photos];
    [menu addItem:[self action:@"Preview Shared Images…" selector:@selector(previewImages:) on:NO]];
    [menu addItem:[self action:@"Use iPad for Previews" selector:@selector(toggleIPadPreviews:) on:HengePreviews.useIPadByDefault]];
    [menu addItem:[self action:@"Recognize Text in Image…" selector:@selector(recognizeText:) on:NO]];
    [menu addItem:NSMenuItem.separatorItem];
    NSMenuItem *lighter = [self action:@"Lighter macOS" selector:@selector(toggleLighter:) on:self.lighter];
    lighter.enabled = !self.busy;
    [menu addItem:lighter];
    if (self.audioKnown && self.audioSaving) { /* retired: only ever offered to turn off */
        NSMenuItem *audio = [self action:@"Audio Power Saving" selector:@selector(toggleAudio:) on:YES];
        audio.enabled = !self.busy;
        [menu addItem:audio];
    }
    NSMenuItem *quiet = [self action:@"Quiet Mac" selector:@selector(toggleQuiet:) on:self.quietOn];
    quiet.enabled = !self.busy && self.quietKnown;
    [menu addItem:quiet];
    NSString *removeTitle = self.downloadedMB > 0 ? [NSString stringWithFormat:@"Remove Downloaded Updates (%@)…", sizeText(self.downloadedMB)]
                                                  : @"Remove Downloaded Updates…";
    NSMenuItem *remove = [self action:removeTitle selector:@selector(removeUpdates:) on:NO];
    remove.enabled = !self.busy && self.downloadedMB > 0;
    [menu addItem:remove];
    self.quietItem = quiet;
    self.removeItem = remove;
    self.mlGPU = self.mlGPUOn;
    NSMenuItem *ml = [self action:@"Machine Learning on the GPU" selector:@selector(toggleMLGPU:) on:self.mlGPU];
    ml.enabled = !self.busy;
    [menu addItem:ml];
    NSMenuItem *services = [[NSMenuItem alloc] initWithTitle:@"Background Services" action:nil keyEquivalent:@""];
    NSMenu *svc = [NSMenu new];
    svc.autoenablesItems = NO;
    NSMenuItem *report = [self action:self.checkingServices ? @"Checking Services…" : @"Save Service Report"
                              selector:@selector(saveServiceReport:) on:NO];
    report.enabled = !self.busy;
    report.toolTip = @"Take two readings ten seconds apart and save them in Shared. No service settings change.";
    [svc addItem:report];
    [svc addItem:NSMenuItem.separatorItem];
    if (![self serviceAllowed]) {
        [svc addItem:info(@"Changing the services below requires a restart with System Integrity Protection off.")];
        [svc addItem:NSMenuItem.separatorItem];
    }
    BOOL anyOff = NO, allOff = YES;
    for (int optIn = 0; optIn < 2; optIn++) { /* the ones that make the Mac less safe after a line of their own */
        BOOL first = YES;
        for (NSDictionary *g in serviceGroups()) {
            if (serviceOptIn(g) != optIn) continue;
            if (optIn && first) [svc addItem:NSMenuItem.separatorItem];
            first = NO;
            BOOL off = serviceOff(g);
            anyOff |= serviceTurnedOff(g); /* something to restore */
            if (!optIn) allOff &= off;
            NSMenuItem *it = [self action:g[@"title"] selector:@selector(toggleService:) on:!off]; /* a check: the service is running */
            it.representedObject = g;
            it.enabled = [self serviceAllowed] && !self.busy;
            it.toolTip = g[@"note"];
            [svc addItem:it];
        }
    }
    [svc addItem:NSMenuItem.separatorItem];
    NSMenuItem *all = [self action:@"Reduce Background Work" selector:@selector(applyAllServices:) on:NO];
    all.enabled = [self serviceAllowed] && !self.busy && !allOff; /* turning an off job off again is harmless */
    [svc addItem:all];
    if (anyOff) {
        NSMenuItem *restore = [self action:@"Restore Background Services" selector:@selector(restoreServices:) on:NO];
        restore.enabled = !self.busy;
        [svc addItem:restore];
    }
    services.submenu = svc;
    services.enabled = YES;
    [menu addItem:services];
    [menu addItem:NSMenuItem.separatorItem];
    NSMenuItem *pause = [self action:@"Pause Mac…" selector:@selector(pauseMac:) on:NO];
    pause.enabled = self.connected;
    [menu addItem:pause];
    NSString *controls = self.status[@"controls"];
    if (self.connected && [controls isKindOfClass:NSString.class]) { // a Henge that can show and hide them for us
        BOOL hidden = [controls isEqual:@"hidden"];
        [menu addItem:[self action:hidden ? @"Show Henge Controls on iPad" : @"Hide Henge Controls on iPad" selector:@selector(toggleControls:) on:NO]];
        NSNumber *autoHide = self.status[@"autoHide"];
        [menu addItem:[self action:@"Hide Controls While Helper Runs" selector:@selector(toggleAutoHide:)
                                on:[autoHide isKindOfClass:NSNumber.class] && autoHide.boolValue]];
    }
    [menu addItem:NSMenuItem.separatorItem];
    [menu addItem:info(@"Henge Helper " HENGE_HELPER_VERSION)];
    [menu addItem:[[NSMenuItem alloc] initWithTitle:@"Quit Henge Helper" action:@selector(terminate:) keyEquivalent:@""]];
    [self refreshAudio];
    [self refreshQuiet];
}

// ---- pausing ----

- (void)askToPause {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        int status = 0;
        request(@"POST", @"/.henge/pause", nil, nil, &status, NULL);
    });
}

- (NSModalResponse)alert:(NSString *)title text:(NSString *)text buttons:(NSArray<NSString *> *)buttons {
    return [self alert:title text:text buttons:buttons critical:NO];
}

// critical: the caution sign, for a choice that makes the Mac less safe.
- (NSModalResponse)alert:(NSString *)title text:(NSString *)text buttons:(NSArray<NSString *> *)buttons critical:(BOOL)critical {
    [NSApp activateIgnoringOtherApps:YES];
    NSAlert *a = [NSAlert new];
    if (critical) a.alertStyle = NSAlertStyleCritical;
    a.messageText = title;
    a.informativeText = text;
    for (NSString *b in buttons) [a addButtonWithTitle:b];
    return [a runModal];
}

- (void)pauseMac:(id)sender {
    (void)sender;
    if ([self alert:@"Pause this Mac?" text:@"Henge saves the Mac as it is and closes it. Resume it from Henge on the iPad to carry on where you left off."
            buttons:@[ @"Pause Mac", @"Cancel" ]] == NSAlertFirstButtonReturn)
        [self askToPause];
}

// Once each time the iPad gets hot (serious), and again if it gets very hot (critical); never pauses on its own.
- (void)offerPauseIfHot {
    NSString *h = self.heat;
    BOOL hot = [h isEqual:@"serious"] || [h isEqual:@"critical"];
    if (!hot) {
        self.alertedHeat = nil;
        return;
    }
    if ([self.alertedHeat isEqual:h] || ([self.alertedHeat isEqual:@"critical"] && [h isEqual:@"serious"])) return;
    self.alertedHeat = h;
    BOOL critical = [h isEqual:@"critical"];
    NSString *title = critical ? @"Your iPad is very hot" : @"Your iPad is getting hot";
    NSString *text = critical ? @"iPadOS is slowing everything down to cool it. Pausing the Mac stops the emulation until you resume it."
                              : @"Pausing the Mac lets it cool down. Henge saves the Mac as it is; resume it from Henge to carry on.";
    if ([self alert:title text:text buttons:@[ @"Pause Mac", @"Not Now" ]] == NSAlertFirstButtonReturn) [self askToPause];
}

// ---- Henge's controls on the iPad (the floating bar) ----

- (void)ask:(NSString *)what {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        int status = 0;
        request(@"POST", [@"/.henge/controls?do=" stringByAppendingString:what], nil, nil, &status, NULL);
    });
}

// Shown as wanted until Henge's next status says so itself.
- (void)assume:(NSString *)key is:(id)value {
    NSMutableDictionary *s = [self.status mutableCopy] ?: [NSMutableDictionary dictionary];
    s[key] = value;
    self.status = s;
}

- (void)toggleControls:(id)sender {
    (void)sender;
    BOOL hidden = [self.status[@"controls"] isEqual:@"hidden"];
    [self ask:hidden ? @"show" : @"hide"];
    [self assume:@"controls" is:hidden ? @"shown" : @"hidden"];
}

- (void)toggleAutoHide:(id)sender {
    (void)sender;
    NSNumber *on = self.status[@"autoHide"];
    BOOL now = !([on isKindOfClass:NSNumber.class] && on.boolValue);
    [self ask:now ? @"autohide-on" : @"autohide-off"];
    [self assume:@"autoHide" is:@(now)];
    if (now) [self assume:@"controls" is:@"hidden"];
}

// ---- the clipboard ----

- (void)toggleSync:(id)sender {
    (void)sender;
    NSUserDefaults *d = NSUserDefaults.standardUserDefaults;
    [d setBool:![d boolForKey:SyncKey] forKey:SyncKey];
    self.lastChange = NSPasteboard.generalPasteboard.changeCount; // what is there now isn't news either way
}

// The device's clipboard, as it changes. The server holds each request until there is something new.
- (void)followDeviceClipboard {
    unsigned long seq = ULONG_MAX >> 1, applied = 0;
    for (;;) @autoreleasepool {
        int status = 0;
        unsigned long now = seq;
        NSData *body = request(@"GET", [NSString stringWithFormat:@"/.henge/clipboard?items=1&since=%lu&applied=%lu", seq, applied],
                               nil, nil, &status, &now);
        if (!body || (status != 200 && status != 204)) {
            sleep(5);
            continue;
        }
        if (now == seq) continue;
        seq = now;
        applied = 0;
        if (status != 200 || ![NSUserDefaults.standardUserDefaults boolForKey:SyncKey]) continue;
        NSDictionary<NSString *, NSData *> *items = parseItems(body);
        if (!items.count) continue;
        // The next poll confirms the actual write, including a refusal when sync is off.
        // A scheduled main-queue block alone is too early to send Command-V.
        __block BOOL wrote = NO;
        dispatch_sync(dispatch_get_main_queue(), ^{
            if (![NSUserDefaults.standardUserDefaults boolForKey:SyncKey]) return;
            NSPasteboardItem *item = [NSPasteboardItem new];
            NSString *text = items[@"text"] ? [[NSString alloc] initWithData:items[@"text"] encoding:NSUTF8StringEncoding] : nil;
            NSString *url = items[@"url"] ? [[NSString alloc] initWithData:items[@"url"] encoding:NSUTF8StringEncoding] : nil;
            if (text) [item setString:text forType:NSPasteboardTypeString];
            if (items[@"rtf"]) [item setData:items[@"rtf"] forType:NSPasteboardTypeRTF];
            if (items[@"png"]) [item setData:items[@"png"] forType:NSPasteboardTypePNG];
            if (url) {
                [item setString:url forType:NSPasteboardTypeURL];
                if (!text) [item setString:url forType:NSPasteboardTypeString];
            }
            NSPasteboard *board = NSPasteboard.generalPasteboard;
            if (!item.types.count) return;
            [board clearContents];
            wrote = [board writeObjects:@[ item ]];
            self.lastChange = board.changeCount;
            if (wrote) self.syncedAt = [NSDate date];
        });
        if (wrote) applied = now;
    }
}

// The Mac's clipboard goes to the device, unless the app that copied it marked it as secret or passing.
- (void)sendClipboard {
    NSPasteboard *board = NSPasteboard.generalPasteboard;
    if (board.changeCount == self.lastChange) return;
    self.lastChange = board.changeCount;
    if (![NSUserDefaults.standardUserDefaults boolForKey:SyncKey]) return;
    NSArray<NSPasteboardType> *types = board.types;
    if ([types containsObject:@"org.nspasteboard.ConcealedType"] || [types containsObject:@"org.nspasteboard.TransientType"]) return;
    NSMutableData *items = [NSMutableData data];
    NSString *text = [board stringForType:NSPasteboardTypeString];
    NSData *rtf = [board dataForType:NSPasteboardTypeRTF];
    if (!text.length && rtf.length) // rich text alone: its words too, for what pastes only plain text
        text = [[NSAttributedString alloc] initWithRTF:rtf documentAttributes:NULL].string;
    if (text.length) addItem(items, "text", [text dataUsingEncoding:NSUTF8StringEncoding]);
    if (rtf.length && items.length + rtf.length < CLIP_MAX) addItem(items, "rtf", rtf);
    NSString *url = [board stringForType:NSPasteboardTypeURL];
    if (url.length && ![url hasPrefix:@"file:"]) addItem(items, "url", [url dataUsingEncoding:NSUTF8StringEncoding]);
    NSData *png = [board dataForType:NSPasteboardTypePNG];
    if (!png) {
        NSData *tiff = [board dataForType:NSPasteboardTypeTIFF];
        if (tiff.length && tiff.length < 4 * CLIP_MAX)
            png = [[NSBitmapImageRep imageRepWithData:tiff] representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
    }
    if (png.length && items.length + png.length < CLIP_MAX) addItem(items, "png", png);
    if (!items.length) return;
    self.syncedAt = [NSDate date];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        int status = 0;
        request(@"PUT", @"/.henge/clipboard", @CLIP_ITEMS, items, &status, NULL);
    });
}

// ---- the shared folder, at ~/Henge ----

// Henge offers the folder two ways. The fast one is a disk of its own that macOS mounts by itself (virtio-fs, from
// Henge build 192); then ~/Henge is a link to it. Without it (older Henge builds) the network share (WebDAV) is mounted
// at ~/Henge, as before.
static NSString *const FastFolder = @"/Volumes/My Shared Files";

- (NSString *)mountPoint { return [NSHomeDirectory() stringByAppendingPathComponent:@"Henge"]; }

- (BOOL)fastFolder {
    struct statfs s;
    return statfs(FastFolder.fileSystemRepresentation, &s) == 0 && !strcmp(s.f_fstypename, "AppleVirtIOFS") &&
           !strcmp(s.f_mntonname, FastFolder.fileSystemRepresentation);
}

// ~/Henge is a link to the fast folder.
- (BOOL)linked {
    return [[NSFileManager.defaultManager destinationOfSymbolicLinkAtPath:self.mountPoint error:NULL] isEqual:FastFolder];
}

// The network share is mounted at ~/Henge (a folder on a disk of its own; a link doesn't count).
- (BOOL)mounted {
    struct stat folder, parent;
    if (lstat(self.mountPoint.fileSystemRepresentation, &folder) != 0 || !S_ISDIR(folder.st_mode) ||
        stat(NSHomeDirectory().fileSystemRepresentation, &parent) != 0)
        return NO;
    return folder.st_dev != parent.st_dev;
}

// mount_webdav needs an empty folder it owns, and fails harmlessly if the share is mounted already.
- (void)keepMounted {
    const char *path = self.mountPoint.fileSystemRepresentation;
    if (self.fastFolder) {
        if (self.linked) return;
        if (self.mounted && unmount(path, 0) != 0) return; /* a file on the network share still open: next time */
        /* The empty folder the network share was mounted on (or nothing) makes way for the link. A folder with files
           in it stays as it is; Open Shared Folder opens the fast folder itself then. */
        rmdir(path);
        symlink(FastFolder.fileSystemRepresentation, path);
        return;
    }
    if (self.linked) unlink(path); /* the fast folder went away (an older Henge): back to the network share */
    [NSFileManager.defaultManager createDirectoryAtPath:self.mountPoint withIntermediateDirectories:YES attributes:nil error:NULL];
    if (self.mounted) return;
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/sbin/mount_webdav"];
    task.arguments = @[ @"-S", @"-v", @"Henge", @"http://" HOST "/", self.mountPoint ];
    task.standardOutput = NSFileHandle.fileHandleWithNullDevice;
    task.standardError = NSFileHandle.fileHandleWithNullDevice;
    [task launchAndReturnError:NULL];
}

- (void)toggleIPadPreviews:(id)sender {
    (void)sender;
    HengePreviews.useIPadByDefault = !HengePreviews.useIPadByDefault;
}

- (void)previewImages:(id)sender {
    (void)sender;
    [self chooseImagesForText:NO];
}

- (void)recognizeText:(id)sender {
    (void)sender;
    [self chooseImagesForText:YES];
}

- (void)chooseImagesForText:(BOOL)recognize {
    if (!self.fastFolder) {
        [self alert:@"Shared disk unavailable" text:@"This action needs the My Shared Files disk. You can still open images in macOS Preview." buttons:@[@"OK"]];
        return;
    }
    HengePreviewRequest post = ^NSData *(NSData *body, int *status) {
        return request(@"POST", @HV_PREVIEW_PATH, @"application/json", body, status, NULL);
    };
    if (recognize) {
        if (!self.recognition) self.recognition = [HengeTextRecognition new];
        [self.recognition chooseFrom:FastFolder request:post];
    } else {
        if (!self.previews) self.previews = [HengePreviews new];
        [self.previews chooseFrom:FastFolder request:post];
    }
}

- (void)openFolder:(id)sender {
    (void)sender;
    [self keepMounted];
    BOOL fast = self.fastFolder;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, fast ? 0 : NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        [NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:fast ? FastFolder : self.mountPoint isDirectory:YES]];
    });
}

- (void)openPhotoDisk:(id)sender {
    (void)sender;
    if (self.openingPhotoDisk) return;
    self.openingPhotoDisk = YES;
    NSString *path = [NSHomeDirectory() stringByAppendingPathComponent:@HV_PHOTO_DISK];
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSString *failure = mountPhotoDisk(path);
        dispatch_async(dispatch_get_main_queue(), ^{
            self.openingPhotoDisk = NO;
            if (failure) [self alert:@"Couldn’t open Henge Photos" text:failure buttons:@[@"OK"]];
            else if (![NSWorkspace.sharedWorkspace openURL:[NSURL fileURLWithPath:path isDirectory:YES]])
                [self alert:@"Henge Photos is mounted" text:@"Choose Henge Photos in your home folder as the import source." buttons:@[@"OK"]];
        });
    });
}

// ---- Henge's macOS tweaks ----

// A shell command as this user; its output, or nil if it failed.
static NSString *run(NSString *command) {
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/bin/sh"];
    task.arguments = @[ @"-c", command ];
    NSPipe *out = [NSPipe pipe];
    task.standardOutput = out;
    task.standardError = out;
    task.standardInput = NSFileHandle.fileHandleWithNullDevice;
    if (![task launchAndReturnError:NULL]) return nil;
    NSData *data = [out.fileHandleForReading readDataToEndOfFile];
    [task waitUntilExit];
    NSString *text = [[NSString alloc] initWithData:data encoding:NSUTF8StringEncoding] ?: @"";
    return task.terminationStatus == 0 ? text : nil;
}

// Lighter macOS (host/share.c, lighten_script) turns window animations off; that is how to tell it is on.
- (BOOL)lighter {
    NSNumber *animations = [[NSUserDefaults.standardUserDefaults persistentDomainForName:NSGlobalDomain] objectForKey:@"NSAutomaticWindowAnimationsEnabled"];
    return animations && !animations.boolValue;
}

- (void)toggleLighter:(id)sender {
    (void)sender;
    BOOL on = self.lighter;
    [self refreshSIP];
    // macOS lets the script write Reduce Motion and Reduce Transparency only with SIP off (host/share.c, lighten_script).
    BOOL access = [self serviceAllowed];
    NSString *effects = on ? @"Window animations, desktop widgets and the screen saver come back. Henge restores the minimize, Launchpad and "
                             @"Quick Look effects unless you changed them again. The wallpaper stays as it is."
                           : @"Henge switches Genie to Scale and shortens the default animations for closing Quick Look and using Launchpad "
                             @"where available. It reduces other window animations, hides desktop widgets, turns off the screen saver "
                             @"and sets a still wallpaper.";
    NSString *motion;
    if (on) {
        motion = access ? @"Reduce Motion and Reduce Transparency turn off if Henge turned them on."
                        : @"Reduce Motion and Reduce Transparency stay as they are.";
    } else {
        motion = access ? @"Henge also turns on Reduce Motion and Reduce Transparency."
                        : @"You can turn on Reduce Motion and Reduce Transparency in System Settings under Accessibility. "
                          @"System Integrity Protection prevents Henge from setting them here.";
    }
    NSString *text = [NSString stringWithFormat:@"%@\n\n%@ Log out and back in for all changes to take effect.", effects, motion];
    if ([self alert:on ? @"Turn off Lighter macOS?" : @"Turn on Lighter macOS?" text:text buttons:@[ on ? @"Turn Off" : @"Turn On", @"Cancel" ]] !=
        NSAlertFirstButtonReturn)
        return;
    self.busy = YES;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSString *out = run([NSString stringWithFormat:@"curl --noproxy '*' -fsS http://" HOST "/.henge/%@ | /bin/sh", on ? @"unlighten" : @"lighten"]);
        dispatch_async(dispatch_get_main_queue(), ^{
            self.busy = NO;
            if (!out) [self alert:@"Henge is not answering" text:@"Lighter macOS was not changed. Try again in a moment." buttons:@[ @"OK" ]];
        });
    });
}

// Audio Power Saving, retired: Sequoia's smart audio routing off (tools/guest-audio-routing.sh). It saved power only at
// Setup Assistant's language chooser (audiomxd spun there); at the desktop the lab measured no difference (0.12-0.19
// host cores either way), and with it off, AVAudioSession's smart routing call crashes, which takes down Safari's media
// (WebKit's GPU process) whenever video starts. So Henge Helper only offers to turn it off. Reading it needs no password.
static NSString *const AudioTool = @"f=$(mktemp) || exit 1; curl --noproxy '*' -fsS http://" HOST "/.henge/audio-routing -o \"$f\" && "
                                   @"/bin/sh \"$f\" %@; r=$?; rm -f \"$f\"; exit $r";

- (void)refreshAudio {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSString *out = run([NSString stringWithFormat:AudioTool, @"status"]);
        dispatch_async(dispatch_get_main_queue(), ^{
            self.audioKnown = out != nil;
            self.audioSaving = [out containsString:@"enabled: false"];
        });
    });
}

// A shell command as root, after macOS asks for the Mac's password (prompt says why). done gets whether it ran and
// worked, and whether the password prompt was cancelled. The command reaches osascript as an argument, so it needs no
// quoting for AppleScript.
- (void)asAdmin:(NSString *)command prompt:(NSString *)prompt done:(void (^)(BOOL ok, BOOL cancelled))done {
    [self asAdmin:command prompt:prompt result:^(BOOL ok, BOOL cancelled, NSString *output) {
        (void)output;
        done(ok, cancelled);
    }];
}

// ...and what the command printed.
- (void)asAdmin:(NSString *)command prompt:(NSString *)prompt result:(void (^)(BOOL ok, BOOL cancelled, NSString *output))done {
    self.busy = YES;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
        NSTask *task = [NSTask new];
        task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/osascript"];
        task.arguments = @[ @"-e", @"on run argv", @"-e", @"do shell script (item 1 of argv) with prompt (item 2 of argv) with administrator privileges",
                            @"-e", @"end run", command, prompt ];
        NSPipe *out = [NSPipe pipe], *err = [NSPipe pipe];
        task.standardOutput = out;
        task.standardError = err;
        BOOL ok = [task launchAndReturnError:NULL];
        NSString *printed = @"", *why = @"";
        if (ok) { /* both stay small: the commands send their chatter to /dev/null */
            printed = [[NSString alloc] initWithData:[out.fileHandleForReading readDataToEndOfFile] encoding:NSUTF8StringEncoding] ?: @"";
            why = [[NSString alloc] initWithData:[err.fileHandleForReading readDataToEndOfFile] encoding:NSUTF8StringEncoding] ?: @"";
            [task waitUntilExit];
        }
        ok = ok && task.terminationStatus == 0;
        BOOL cancelled = [why containsString:@"-128"]; // the password prompt's Cancel
        dispatch_async(dispatch_get_main_queue(), ^{
            self.busy = NO;
            done(ok, cancelled, printed);
        });
    });
}

static NSString *const AudioOffText = @"It makes Safari's video crash, and it saves no power that Henge can measure. Sequoia's audio routing comes back "
                                      @"as it was. macOS asks for your password, and the change takes effect when the Mac restarts.";
static NSString *const AudioOfferedKey = @"AudioSavingOffOffered";

- (void)offerAudioOffOnce {
    if (!self.audioKnown || !self.audioSaving || self.busy || [NSUserDefaults.standardUserDefaults boolForKey:AudioOfferedKey]) return;
    [NSUserDefaults.standardUserDefaults setBool:YES forKey:AudioOfferedKey];
    if ([self alert:@"Turn off Audio Power Saving?" text:AudioOffText buttons:@[ @"Turn Off", @"Not Now" ]] == NSAlertFirstButtonReturn)
        [self toggleAudioOff];
}

- (void)toggleAudio:(id)sender {
    (void)sender;
    if (!self.audioSaving ||
        [self alert:@"Turn off Audio Power Saving?" text:AudioOffText buttons:@[ @"Turn Off", @"Cancel" ]] != NSAlertFirstButtonReturn)
        return;
    [self toggleAudioOff];
}

- (void)toggleAudioOff {
    NSString *command = [NSString stringWithFormat:AudioTool, @"restore"];
    [self asAdmin:command prompt:@"Henge Helper wants to change how Sequoia routes audio." done:^(BOOL ok, BOOL cancelled) {
        [self refreshAudio];
        if (ok) [self alert:@"Restart the Mac to finish" text:@"Sequoia reads this setting when it starts." buttons:@[ @"OK" ]];
        else if (!cancelled)
            [self alert:@"Audio Power Saving was not changed" text:@"Henge did not answer, or the change failed. Try again in a moment." buttons:@[ @"OK" ]];
    }];
}

// Quiet Mac (tools/guest-quiet-mac.sh, in this app's Resources): no automatic macOS or App Store updates. Reading it
// needs no password.
- (NSString *)quietTool { return [NSBundle.mainBundle pathForResource:@"quiet-mac" ofType:@"sh"]; }

// Run a bundled script as the logged-in user. Only a successful invocation supplies output.
static NSString *toolOutput(NSString *tool, NSString *action) {
    if (!tool) return nil;
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/bin/sh"];
    task.arguments = action ? @[ tool, action ] : @[ tool ];
    NSPipe *out = [NSPipe pipe];
    task.standardOutput = out;
    task.standardError = NSFileHandle.fileHandleWithNullDevice;
    task.standardInput = NSFileHandle.fileHandleWithNullDevice;
    if (![task launchAndReturnError:NULL]) return nil;
    NSString *text = [[NSString alloc] initWithData:[out.fileHandleForReading readDataToEndOfFile] encoding:NSUTF8StringEncoding];
    [task waitUntilExit];
    return task.terminationStatus == 0 ? text : nil;
}

// Take the readings off the menu thread. The only write is the report the user asked for.
- (void)saveServiceReport:(id)sender {
    (void)sender;
    if (self.busy) return;
    self.checkingServices = self.busy = YES;
    // Use the same live reading as the menu. Here csrutil can say enabled even with a custom configuration.
    [self refreshSIP];
    NSString *sip = self.sipKnown ? [NSString stringWithFormat:@"%@ (active configuration 0x%x)", self.sipLabel, self.sipConfig]
                                  : @"System Integrity Protection: active configuration unavailable";
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSString *report = toolOutput([NSBundle.mainBundle pathForResource:@"check-services" ofType:@"sh"], nil);
        if (report.length) report = [NSString stringWithFormat:@"Henge Helper at report start — %@\n%@", sip, report];
        NSString *folder = self.fastFolder ? FastFolder : (self.mounted ? self.mountPoint : nil);
        NSDateFormatter *stamp = [NSDateFormatter new];
        stamp.locale = [NSLocale localeWithLocaleIdentifier:@"en_US_POSIX"];
        stamp.dateFormat = @"yyyy-MM-dd-HHmmss";
        NSString *name = [NSString stringWithFormat:@"Henge-services-%@.txt", [stamp stringFromDate:NSDate.date]];
        NSError *error = nil;
        BOOL saved = report.length && folder && [[report dataUsingEncoding:NSUTF8StringEncoding]
            writeToFile:[folder stringByAppendingPathComponent:name] options:NSDataWritingWithoutOverwriting error:&error];
        dispatch_async(dispatch_get_main_queue(), ^{
            self.checkingServices = self.busy = NO;
            if (!report.length) {
                [self alert:@"Couldn’t read service information" text:@"Try again in a moment." buttons:@[ @"OK" ]];
            } else if (saved) {
                [self alert:@"Service report saved"
                       text:[NSString stringWithFormat:@"On your iPad, open Files → On My iPad → Henge → Shared → %@.", name]
                    buttons:@[ @"OK" ]];
            } else if ([self alert:@"Couldn’t save to Shared" text:error.localizedDescription ?: @"The shared folder isn’t mounted."
                           buttons:@[ @"Copy Report", @"Cancel" ]] == NSAlertFirstButtonReturn) {
                NSPasteboard *p = NSPasteboard.generalPasteboard;
                [p clearContents];
                [p setString:report forType:NSPasteboardTypeString];
            }
        });
    });
}

- (void)refreshQuiet {
    NSString *tool = self.quietTool;
    if (!tool) return;
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        NSString *status = toolOutput(tool, @"status"), *downloads = toolOutput(tool, @"downloads");
        NSInteger mb = -1;
        NSScanner *scan = downloads ? [NSScanner scannerWithString:downloads] : nil;
        if (scan && [scan scanString:@"Downloaded updates:" intoString:NULL] && ![scan scanInteger:&mb]) mb = -1;
        dispatch_async(dispatch_get_main_queue(), ^{
            self.quietKnown = status != nil;
            self.quietOn = [status containsString:@"Quiet Mac: on"];
            self.downloadedMB = mb;
            // The menu may be open: measuring takes a moment (du over the downloads).
            self.quietItem.state = self.quietOn ? NSControlStateValueOn : NSControlStateValueOff;
            self.quietItem.enabled = !self.busy && self.quietKnown;
            self.removeItem.title = mb > 0 ? [NSString stringWithFormat:@"Remove Downloaded Updates (%@)…", sizeText(mb)] : @"Remove Downloaded Updates…";
            self.removeItem.enabled = !self.busy && mb > 0;
        });
    });
}

static NSString *const QuietText = @"macOS downloads updates by itself, whole new versions of macOS among them (13 GB and more), and "
                                   @"unpacking them keeps the emulated CPUs busy for a long time, at a cost in the iPad's battery and storage. A "
                                   @"new macOS may also not run on this version of Henge.\n\nQuiet Mac turns off automatic update downloads and "
                                   @"installs, App Store ones too. You can still update from System Settings. macOS asks for your password.";

- (void)setQuiet:(BOOL)on {
    NSString *tool = self.quietTool;
    if (!tool) return;
    NSString *command = [NSString stringWithFormat:@"/bin/sh '%@' %@", [tool stringByReplacingOccurrencesOfString:@"'" withString:@"'\\''"],
                                                   on ? @"apply" : @"restore"];
    [self asAdmin:command prompt:on ? @"Henge Helper wants to turn off automatic updates." : @"Henge Helper wants to turn automatic updates back on."
             done:^(BOOL ok, BOOL cancelled) {
                 [self refreshQuiet];
                 if (ok && on)
                     [self alert:@"Quiet Mac is on"
                            text:@"A download that is already under way stops when the Mac restarts, and macOS deletes what it had. macOS may still say "
                                 @"an update is available."
                         buttons:@[ @"OK" ]];
                 else if (!ok && !cancelled)
                     [self alert:@"Quiet Mac was not changed" text:@"The change failed. Try again in a moment." buttons:@[ @"OK" ]];
             }];
}

- (void)toggleQuiet:(id)sender {
    (void)sender;
    [NSUserDefaults.standardUserDefaults setBool:YES forKey:QuietOfferedKey];
    BOOL on = self.quietOn;
    NSString *text = on ? @"Automatic update downloads and installs, App Store ones too, go back to how they were before. macOS asks "
                          @"for your password."
                        : QuietText;
    if ([self alert:on ? @"Turn off Quiet Mac?" : @"Turn on Quiet Mac?" text:text buttons:@[ on ? @"Turn Off" : @"Turn On", @"Cancel" ]] !=
        NSAlertFirstButtonReturn)
        return;
    [self setQuiet:!on];
}

// macOS keeps updates it downloaded until they are installed, where not even root may delete them; it deletes them
// itself when it restarts with automatic downloads off (tools/guest-quiet-mac.sh, remove-updates).
- (void)removeUpdates:(id)sender {
    (void)sender;
    NSString *tool = self.quietTool;
    if (!tool) return;
    NSString *text = [NSString stringWithFormat:@"macOS keeps %@ of updates it downloaded until they are installed. Henge Helper turns on Quiet Mac "
                                                @"and restarts the Mac; macOS deletes the downloads as it restarts, and the space goes back to your "
                                                @"iPad. Save your work first. You can still update from System Settings. macOS asks for your password.",
                                                self.downloadedMB > 0 ? sizeText(self.downloadedMB) : @"the space"];
    if ([self alert:@"Remove downloaded updates?" text:text buttons:@[ @"Remove and Restart", @"Cancel" ]] != NSAlertFirstButtonReturn) return;
    [NSUserDefaults.standardUserDefaults setBool:YES forKey:QuietOfferedKey];
    NSString *command = [NSString stringWithFormat:@"/bin/sh '%@' remove-updates", [tool stringByReplacingOccurrencesOfString:@"'" withString:@"'\\''"]];
    [self asAdmin:command prompt:@"Henge Helper wants to remove downloaded macOS updates and restart the Mac." done:^(BOOL ok, BOOL cancelled) {
        [self refreshQuiet];
        if (!ok && !cancelled) [self alert:@"Nothing was changed" text:@"The change failed. Try again in a moment." buttons:@[ @"OK" ]];
    }];
}

// Once per Mac account, while Quiet Mac is off: most Macs on Henge are downloading something they will never install.
- (void)offerQuietOnce {
    if (!self.quietKnown || self.quietOn || self.busy || [NSUserDefaults.standardUserDefaults boolForKey:QuietOfferedKey]) return;
    [NSUserDefaults.standardUserDefaults setBool:YES forKey:QuietOfferedKey];
    if ([self alert:@"Turn on Quiet Mac?" text:[QuietText stringByAppendingString:@" You can change this later in the Henge Helper menu."]
            buttons:@[ @"Turn On", @"Not Now" ]] == NSAlertFirstButtonReturn)
        [self setQuiet:YES];
}

// Machine Learning on the GPU. Core ML runs ML Program models (Capture One's Enhanced Denoise among them) through its
// newer engine, E5, which never uses the Mac's paravirtual GPU: MPSGraph's ahead-of-time compile wants a native
// applegpu_g* architecture and this GPU reports AIR (air64_v27). The classic engine does use it once Henge has cleared
// kern.hv_vmm_present (host/dt_fixup.c, 2 minutes after the Mac starts). Core ML picks the engine from the feature flag
// CoreML/MLE5Engine, which macOS reads from this file when it starts. Lab, 4 conv layers: GPU 13 ms, E5 on the
// emulated CPU 62 ms; a model the app keeps on the CPU runs slower on the classic engine (91 ms).
static NSString *const MLFlagFile = @"/Library/Preferences/FeatureFlags/Domain/CoreML.plist";

- (BOOL)mlGPUOn {
    NSDictionary *flags = [NSDictionary dictionaryWithContentsOfFile:MLFlagFile];
    NSDictionary *e5 = flags[@"MLE5Engine"];
    return [e5 isKindOfClass:NSDictionary.class] && [e5[@"Enabled"] isKindOfClass:NSNumber.class] && ![e5[@"Enabled"] boolValue];
}

- (void)toggleMLGPU:(id)sender {
    (void)sender;
    BOOL on = self.mlGPUOn;
    NSString *text = on ? @"Core ML goes back to its newer engine, which runs on the emulated CPU here. macOS asks for your password; restart the Mac "
                          @"to finish."
                        : @"Apps that use Core ML, Capture One's Enhanced Denoise among them, run their models on the GPU instead of the emulated "
                          @"CPU: several times faster in Henge's tests. A model an app keeps on the CPU gets slower; if an app does, turn this off "
                          @"again. macOS asks for your password. Restart the Mac to finish, and wait about two minutes after it starts before "
                          @"opening such an app.";
    if ([self alert:on ? @"Turn off Machine Learning on the GPU?" : @"Turn on Machine Learning on the GPU?" text:text
            buttons:@[ on ? @"Turn Off" : @"Turn On", @"Cancel" ]] != NSAlertFirstButtonReturn)
        return;
    NSString *plist = @"<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n<!DOCTYPE plist PUBLIC \"-//Apple//DTD PLIST 1.0//EN\" "
                      @"\"http://www.apple.com/DTDs/PropertyList-1.0.dtd\">\n<plist version=\"1.0\"><dict><key>MLE5Engine</key><dict>"
                      @"<key>Enabled</key><false/></dict></dict></plist>\n";
    NSString *command = on ? [NSString stringWithFormat:@"rm -f '%@'", MLFlagFile]
                           : [NSString stringWithFormat:@"mkdir -p '%@' && printf '%%s' '%@' > '%@' && chmod 644 '%@'",
                                                        MLFlagFile.stringByDeletingLastPathComponent, plist, MLFlagFile, MLFlagFile];
    [self asAdmin:command prompt:on ? @"Henge Helper wants to put Core ML back on its newer engine." : @"Henge Helper wants to let Core ML use the GPU."
             done:^(BOOL ok, BOOL cancelled) {
                 if (ok) [self alert:@"Restart the Mac to finish" text:@"macOS reads this setting when it starts." buttons:@[ @"OK" ]];
                 else if (!cancelled) [self alert:@"Nothing was changed" text:@"The change failed. Try again in a moment." buttons:@[ @"OK" ]];
             }];
}

// ---- updating itself ----

// When Henge brings another version: unpack it over this app and leave with an error, so launchd starts the new one.
- (void)checkForUpdate {
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_UTILITY, 0), ^{
        int status = 0;
        NSData *body = request(@"GET", @"/.henge/helper-version", nil, nil, &status, NULL);
        NSString *version = status == 200 ? [[[NSString alloc] initWithData:body encoding:NSUTF8StringEncoding]
                                                 stringByTrimmingCharactersInSet:NSCharacterSet.whitespaceAndNewlineCharacterSet]
                                           : nil;
        NSUserDefaults *d = NSUserDefaults.standardUserDefaults;
        if (!version.length || [version isEqual:@HENGE_HELPER_VERSION] || [[d stringForKey:@"TriedVersion"] isEqual:version]) return;
        [d setObject:version forKey:@"TriedVersion"]; // once: a package that doesn't say what it is can't loop
        NSString *app = NSBundle.mainBundle.bundlePath;
        if (![app hasSuffix:@".app"] || ![NSFileManager.defaultManager isWritableFileAtPath:app.stringByDeletingLastPathComponent]) return;
        NSString *command = [NSString stringWithFormat:
            @"set -e; T=$(mktemp -d); trap 'rm -rf \"$T\"' 0; curl --noproxy '*' -fsS http://" HOST "/.henge/helper -o \"$T/h.tgz\"; "
            @"tar -xzf \"$T/h.tgz\" -C \"$T\"; [ -x \"$T/Henge Helper.app/Contents/MacOS/Henge Helper\" ]; "
            @"rm -rf '%@.old'; mv '%@' '%@.old'; mv \"$T/Henge Helper.app\" '%@'; rm -rf '%@.old'",
            app, app, app, app, app];
        if (run(command)) exit(75);
    });
}

@end

// Lab: `Henge Helper --service-script KEY|all off|on` prints the root command a switch runs (all: every group
// Reduce Background Work turns off) and the jobs each group found here, for a test to run by hand with sudo.
static int labServices(const char *key, const char *state) {
    BOOL off = !strcmp(state, "off");
    if (!off && strcmp(state, "on")) return 2;
    NSString *k = @(key);
    NSMutableArray *parts = [NSMutableArray array];
    for (NSDictionary *g in serviceGroups()) {
        if ([k isEqual:@"all"] ? serviceOptIn(g) : ![g[@"key"] isEqual:k]) continue;
        NSMutableArray *labels = [NSMutableArray array];
        for (NSArray *job in g[@"found"]) [labels addObject:[NSString stringWithFormat:@"%@/%@", job[0], job[2]]];
        printf("# %s: %s\n", [g[@"key"] UTF8String], [[labels componentsJoinedByString:@" "] UTF8String]);
        [parts addObject:serviceScript(g, !off)];
    }
    if (!parts.count) return 1;
    printf("%s; exit 0\n", [[parts componentsJoinedByString:@"; "] UTF8String]);
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 4 && !strcmp(argv[1], "--service-script")) {
        @autoreleasepool {
            return labServices(argv[2], argv[3]);
        }
    }
    @autoreleasepool {
        NSApplication *app = NSApplication.sharedApplication;
        app.activationPolicy = NSApplicationActivationPolicyAccessory;
        Helper *helper = [Helper new];
        app.delegate = helper;
        [app run];
    }
    return 0;
}
