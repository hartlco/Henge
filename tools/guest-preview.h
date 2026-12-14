#import <AppKit/AppKit.h>
#import "preview.h"

typedef NSData *(^HengePreviewRequest)(NSData *body, int *status);

// One selection at a time. The Helper keeps this controller while the panel is open.
@interface HengePreviews : NSObject <NSWindowDelegate>
@property(class) BOOL useIPadByDefault;
- (void)chooseFrom:(NSString *)root request:(HengePreviewRequest)request;
@end

@interface HengeTextRecognition : NSObject <NSWindowDelegate>
- (void)chooseFrom:(NSString *)root request:(HengePreviewRequest)request;
@end
