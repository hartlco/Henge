#import "../tools/guest-sleep.h"
#include <assert.h>

static NSDictionary *active(NSString *type) {
    return @{@"AssertLevel": @255, @"AssertType": type};
}

int main(void) {
    @autoreleasepool {
        assert([sleepBlocker(nil) isEqual:@"unknown"]);
        NSDictionary *mirror = @{@"AssertLevel": @255, @"AssertType": @"PreventUserIdleSystemSleep",
                                 @"Process Name": @"powerd", @"AssertName": @"Powerd - Prevent sleep while display is on"};
        NSDictionary *off = @{@"AssertLevel": @0, @"AssertType": @"PreventSystemSleep"};
        assert([sleepBlocker(@{@1: @[mirror, off, active(@"UserIsActive")]}) isEqual:@"clear"]);
        for (NSString *type in @[@"PreventUserIdleSystemSleep", @"PreventSystemSleep", @"NoIdleSleepAssertion",
                                 @"NetworkClientActive", @"BackgroundTask", @"SoftwareUpdateTask"]) {
            assert([sleepBlocker(@{@1: @[mirror], @2: @[active(type)]}) isEqual:@"system"]);
        }
        assert([sleepBlocker(@{@1: @[mirror, active(@"PreventUserIdleDisplaySleep")]}) isEqual:@"display"]);
        // Exercise the real read-only IOKit path with an assertion we own.
        IOPMAssertionID token;
        assert(IOPMAssertionCreateWithName(kIOPMAssertPreventUserIdleSystemSleep, kIOPMAssertionLevelOn,
                                          CFSTR("Henge sleep test"), &token) == kIOReturnSuccess);
        NSString *answer = checkSleepAssertions();
        IOPMAssertionRelease(token);
        assert([answer isEqual:@"system"] || [answer isEqual:@"display"]);
        puts("Guest power assertions passed");
    }
}
