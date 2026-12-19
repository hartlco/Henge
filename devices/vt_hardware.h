#ifndef HENGE_VT_HARDWARE_H
#define HENGE_VT_HARDWARE_H

#import <VideoToolbox/VideoToolbox.h>

/* In Henge's own host, never use a software encoder on the iPad. Even a successful
   prepare is insufficient: the first actual input can still be refused. */
static inline OSStatus vt_open_hardware_encoder(uint32_t codec, int width, int height, VTCompressionSessionRef *out) {
    if (@available(iOS 17.4, *)) {
        NSDictionary *spec = @{(__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder: @YES};
        return VTCompressionSessionCreate(NULL, width, height, codec, (__bridge CFDictionaryRef)spec,
                                          NULL, NULL, NULL, NULL, out);
    }
    return kVTCouldNotFindVideoEncoderErr;
}

#endif
