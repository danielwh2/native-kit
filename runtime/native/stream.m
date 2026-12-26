#import "host.h"
#include <unistd.h>

// One lane per tab. Only the main run loop touches command queues or WebKit.
// Keep the legacy untagged protocol in order, including validation failures.
static NSMutableArray<NSData *> *incoming;
static NSMutableArray<NSArray *> *ready;
static NSMutableDictionary<NSString *,NSMutableArray *> *lanes;
static dispatch_semaphore_t space;
static NSData *ticket, *requestID;
static BOOL eof, legacy;
static NSUInteger outstanding;

BOOL Streaming(void) { return incoming != nil; }

static void SubmitLine(NSData *line) {
    dispatch_semaphore_wait(space, DISPATCH_TIME_FOREVER);
    dispatch_async(dispatch_get_main_queue(), ^{ [incoming addObject:line]; });
}

static void Reader(void) {
    unsigned char bytes[16384];
    NSMutableData *line = [NSMutableData data];
    BOOL overflow = NO;
    for (;;) {
        ssize_t count = read(STDIN_FILENO,bytes,sizeof bytes);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) break;
        @autoreleasepool {
            for (ssize_t offset = 0; offset < count;) {
                unsigned char *start = bytes + offset;
                unsigned char *end = memchr(start,'\n',count-offset);
                size_t size = end ? (size_t)(end-start) : (size_t)(count-offset);
                if (line.length + size > 1048576) overflow = YES;
                if (!overflow) [line appendBytes:start length:size];
                offset += size;
                if (end) {
                    SubmitLine(overflow || !line.length ? [NSData dataWithBytes:"!" length:1] : line);
                    overflow = NO;
                    line = [NSMutableData data];
                    offset++;
                }
            }
        }
    }
    if (overflow || line.length) SubmitLine(overflow ? [NSData dataWithBytes:"!" length:1] : line);
    dispatch_async(dispatch_get_main_queue(), ^{ eof = YES; });
}

static void Start(void) {
    if (!getenv("DORMER_SYSTEM_DRAWING")) {
        [NSUserDefaults.standardUserDefaults registerDefaults:@{@"WebKitDebugAcceleratedDrawingEnabled":@NO}];
    }
    incoming = [NSMutableArray array];
    ready = [NSMutableArray array];
    lanes = [NSMutableDictionary dictionary];
    space = dispatch_semaphore_create(32);
    dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED,0), ^{ @autoreleasepool { Reader(); } });
}

uint64_t dormer_host_begin(const void *bytes, size_t size) {
    if (Streaming()) requestID = size ? [NSData dataWithBytes:bytes length:size] : [NSData dataWithBytes:"-" length:1];
    return 1;
}

static void RunLane(NSString *key) {
    NSMutableArray *lane = lanes[key];
    if (!lane.count) { [lanes removeObjectForKey:key]; return; }
    dispatch_block_t start = lane.firstObject;
    start();
}

void DMREnqueue(NSString *domain, NSString *name, Object args, NSString *script) {
    NSString *key;
    if (args[@"sceneTabId"]) {
        key = [@"tab:" stringByAppendingString:args[@"sceneTabId"]];
    } else if ([domain isEqual:@"web"] || ([domain isEqual:@"scene"] && ![name isEqual:@"scene_diff"])) {
        key = [@"tab:" stringByAppendingString:args[@"tabId"] ?: @"default"];
    } else if ([domain isEqual:@"scene"]) {
        key = @"scene:diff";
    } else {
        key = domain;
    }
    NSData *token = requestID;
    legacy = [token isEqualToData:[NSData dataWithBytes:"-" length:1]];
    outstanding++;
    if (!lanes[key]) lanes[key] = [NSMutableArray array];
    [lanes[key] addObject:^{
        Invoke(domain,name,args,script,^(Object result) {
            [ready addObject:@[token,Encoded(result)]];
            [lanes[key] removeObjectAtIndex:0];
            RunLane(key);
        });
    }];
    if (lanes[key].count == 1) RunLane(key);
}

uint64_t dormer_host_ticket(void) { return ticket ? Store(ticket) : 0; }

uint64_t dormer_host_line(void) {
    @autoreleasepool {
        if (!incoming) Start();
        ticket = nil;
        while (true) {
            if (ready.count) {
                NSArray *reply = ready.firstObject;
                [ready removeObjectAtIndex:0];
                ticket = reply[0];
                if ([ticket isEqualToData:[NSData dataWithBytes:"-" length:1]]) legacy = NO;
                outstanding--;
                return Store(reply[1]);
            }
            if (incoming.count && !legacy && outstanding < 32) {
                NSData *line = incoming.firstObject;
                [incoming removeObjectAtIndex:0];
                dispatch_semaphore_signal(space);
                return Store(line);
            }
            if (eof && !incoming.count && !outstanding) { SceneShutdown(); return 0; }
            if (outstanding) { Pump(); continue; }
            @autoreleasepool {
                // Drain already queued events before sleeping. The AppKit peek can
                // itself run Reader's main-queue blocks, so recheck input and EOF.
                if ([NSApp nextEventMatchingMask:NSEventMaskAny untilDate:NSDate.distantPast
                                          inMode:NSDefaultRunLoopMode dequeue:NO]) {
                    Pump();
                } else if (!incoming.count && !eof) {
                    // Input, EOF and WebKit sources wake the idle loop early.
                    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 1.0, true);
                }
            }
        }
    }
}
