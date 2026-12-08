#ifndef HENGEVM_VT_API_H
#define HENGEVM_VT_API_H

/* The public VideoToolbox, CoreMedia and CoreVideo calls Henge decodes with itself (devices/vt_host.c, vt_bench.c),
   taken by name: nothing to link, as devices/virtio_vt.c takes Apple's host side. */

#include <CoreFoundation/CoreFoundation.h>
#include <stdint.h>

typedef const void *VtRef;
typedef struct { int64_t value; int32_t timescale; uint32_t flags; int64_t epoch; } VtTime; /* CMTime */
typedef struct { VtTime duration, pts, dts; } VtTiming;                                    /* CMSampleTimingInfo */
typedef void (^VtOutput)(OSStatus status, uint32_t info, VtRef image, VtTime pts, VtTime duration);

typedef struct {
    OSStatus (*describe)(CFAllocatorRef, const uint8_t *, size_t, CFStringEncoding, CFStringRef, VtRef *);
    OSStatus (*block_create)(CFAllocatorRef, void *, size_t, CFAllocatorRef, const void *, size_t, size_t, uint32_t, VtRef *);
    OSStatus (*sample_create)(CFAllocatorRef, VtRef, VtRef, long, long, const VtTiming *, long, const size_t *, VtRef *);
    OSStatus (*session_create)(CFAllocatorRef, VtRef, CFDictionaryRef, CFDictionaryRef, const void *, VtRef *);
    OSStatus (*decode)(VtRef, VtRef, uint32_t, uint32_t *, VtOutput);
    OSStatus (*wait)(VtRef);
    void (*invalidate)(VtRef);
    unsigned char (*hw_supported)(uint32_t);
    void (*supplemental)(uint32_t);
    uint32_t (*pixel_format)(VtRef);
    int32_t (*lock)(VtRef, uint64_t);
    int32_t (*unlock)(VtRef, uint64_t);
    size_t (*planes)(VtRef);
    void *(*plane_base)(VtRef, size_t);
    size_t (*plane_row)(VtRef, size_t);
    size_t (*plane_height)(VtRef, size_t);
    void *(*base)(VtRef);
    size_t (*row)(VtRef);
    size_t (*height)(VtRef);
    VtRef (*iosurface)(VtRef);
    CFStringRef iso; /* kCMImageDescriptionFlavor_ISOFamily */
} VtApi;

extern VtApi vtapi;
/* 1 once every call is there (also registers the VP9 and AV1 supplemental decoders where there are such). */
int vtapi_load(void);

#endif
