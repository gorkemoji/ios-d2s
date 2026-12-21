/* MIT. Stand-in for Apple's CommCenter when no cellular baseband daemon is active.
 * Based on Jesvi-iOS tools/cellular/redwood-commcenter.m.
 * Claims:
 *   - com.apple.commcenter.coretelephony.xpc via NSXPCListener (CTXPCServiceInterface)
 *   - com.apple.commcenter.xpc via xpc_connection_create_mach_service listener
 * so SpringBoard and Settings -> Wi-Fi never block waiting on missing telephony XPC. */
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <objc/message.h>
#include <dlfcn.h>
#include <stdio.h>
#include <sys/stat.h>
#include <xpc/xpc.h>

struct blk { void *isa; int flags, reserved; void (*invoke)(void *, ...); };

static Protocol *svc_proto;
static NSMutableSet *seen;

static const char *method_types(SEL sel) {
    struct objc_method_description m = protocol_getMethodDescription(svc_proto, sel, YES, YES);
    if (!m.types) m = protocol_getMethodDescription(svc_proto, sel, NO, YES);
    return m.types;
}

static void reply_zero(id block) {
    if (!block) return;
    struct blk *b = (__bridge struct blk *)block;
    ((void (*)(void *, long, long, long, long, long, long, long,
               double, double, double, double, double, double, double, double))b->invoke)
        ((__bridge void *)block, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
}

@interface D2SCommCenter : NSObject <NSXPCListenerDelegate>
@end

@implementation D2SCommCenter
- (NSMethodSignature *)methodSignatureForSelector:(SEL)sel {
    const char *t = method_types(sel);
    if (t) return [NSMethodSignature signatureWithObjCTypes:t];
    return [super methodSignatureForSelector:sel];
}
- (BOOL)respondsToSelector:(SEL)sel {
    return method_types(sel) != NULL || [super respondsToSelector:sel];
}
- (void)forwardInvocation:(NSInvocation *)inv {
    NSString *name = NSStringFromSelector(inv.selector);
    BOOL first = NO;
    @synchronized (seen) {
        if (![seen containsObject:name]) { [seen addObject:name]; first = YES; }
    }
    if (first) { NSLog(@"d2s-commcenter: called %@", name); }
    NSMethodSignature *sig = inv.methodSignature;
    for (NSUInteger i = 2; i < sig.numberOfArguments; i++) {
        const char *t = [sig getArgumentTypeAtIndex:i];
        if (t[0] == '@' && t[1] == '?') {
            __unsafe_unretained id blk = nil;
            [inv getArgument:&blk atIndex:(NSInteger)i];
            reply_zero(blk);
        }
    }
}
- (BOOL)listener:(NSXPCListener *)l shouldAcceptNewConnection:(NSXPCConnection *)c {
    (void)l;
    c.exportedInterface = [NSXPCInterface interfaceWithProtocol:svc_proto];
    c.exportedObject = self;
    NSLog(@"d2s-commcenter: NSXPC client pid %d", c.processIdentifier);
    [c resume];
    return YES;
}
@end

static void start_raw_xpc_listener(const char *svc_name) {
    typedef xpc_connection_t (*xpc_cms_fn)(const char *, dispatch_queue_t, uint64_t);
    xpc_cms_fn fn = (xpc_cms_fn)dlsym(RTLD_DEFAULT, "xpc_connection_create_mach_service");
    if (!fn) {
        NSLog(@"d2s-commcenter: xpc_connection_create_mach_service missing");
        return;
    }
    xpc_connection_t listener = fn(svc_name, dispatch_get_main_queue(), (1 << 0) /* XPC_CONNECTION_MACH_SERVICE_LISTENER */);
    if (!listener) {
        NSLog(@"d2s-commcenter: failed to create listener for %s", svc_name);
        return;
    }
    xpc_connection_set_event_handler(listener, ^(xpc_object_t event) {
        if (xpc_get_type(event) != XPC_TYPE_CONNECTION) return;
        xpc_connection_t peer = (xpc_connection_t)event;
        xpc_connection_set_event_handler(peer, ^(xpc_object_t msg) {
            if (xpc_get_type(msg) == XPC_TYPE_DICTIONARY) {
                xpc_object_t reply = xpc_dictionary_create_reply(msg);
                if (reply) {
                    xpc_connection_send_message(peer, reply);
                }
            }
        });
        xpc_connection_resume(peer);
    });
    xpc_connection_resume(listener);
    NSLog(@"d2s-commcenter: listening on raw XPC %s", svc_name);
}

int main(void) {
    @autoreleasepool {
        struct stat st;
        if (!stat("/var/root/cell-nocommcenter", &st)) {
            NSLog(@"d2s-commcenter: kill switch set, exiting");
            return 0;
        }
        dlopen("/System/Library/Frameworks/CoreTelephony.framework/CoreTelephony", RTLD_NOW);
        svc_proto = objc_getProtocol("CTXPCServiceInterface");
        if (!svc_proto) {
            NSLog(@"d2s-commcenter: no CTXPCServiceInterface");
            return 1;
        }
        seen = [NSMutableSet set];
        static D2SCommCenter *cc;
        cc = [D2SCommCenter new];
        NSXPCListener *l = ((id (*)(id, SEL, id))objc_msgSend)(
            [NSXPCListener alloc],
            sel_registerName("initWithMachServiceName:"),
            @"com.apple.commcenter.coretelephony.xpc");
        l.delegate = cc;
        [l resume];

        start_raw_xpc_listener("com.apple.commcenter.xpc");
        start_raw_xpc_listener("com.apple.commcenter.cupolicy.xpc");
        start_raw_xpc_listener("com.apple.commcenter.atcs.xpc");
        start_raw_xpc_listener("com.apple.commcenter.ari.rt.xpc");
        start_raw_xpc_listener("com.apple.CellularPlanDaemon.xpc");
        start_raw_xpc_listener("com.apple.aps.CommCenter");
        start_raw_xpc_listener("com.apple.basebandd.xpc");
        start_raw_xpc_listener("com.apple.commcenter.carrierspace.xpc");
        start_raw_xpc_listener("com.apple.commcenter.mobile-helper-cbupdateservice");
        start_raw_xpc_listener("com.apple.ipTelephony");

        NSLog(@"d2s-commcenter: ready (coretelephony.xpc + commcenter.xpc)");
        [[NSRunLoop mainRunLoop] run];
    }
    return 0;
}
