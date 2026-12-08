#include "vt_api.h"

#include <dlfcn.h>
#include <pthread.h>

VtApi vtapi;

static int loaded;

static void load(void) {
    void *vt = dlopen("/System/Library/Frameworks/VideoToolbox.framework/VideoToolbox", RTLD_LAZY);
    void *cm = dlopen("/System/Library/Frameworks/CoreMedia.framework/CoreMedia", RTLD_LAZY);
    void *cv = dlopen("/System/Library/Frameworks/CoreVideo.framework/CoreVideo", RTLD_LAZY);
    if (!vt || !cm || !cv) return;
    VtApi *f = &vtapi;
    f->describe = dlsym(cm, "CMVideoFormatDescriptionCreateFromBigEndianImageDescriptionData");
    f->block_create = dlsym(cm, "CMBlockBufferCreateWithMemoryBlock");
    f->sample_create = dlsym(cm, "CMSampleBufferCreateReady");
    CFStringRef *iso = dlsym(cm, "kCMImageDescriptionFlavor_ISOFamily");
    f->iso = iso ? *iso : NULL;
    f->session_create = dlsym(vt, "VTDecompressionSessionCreate");
    f->decode = dlsym(vt, "VTDecompressionSessionDecodeFrameWithOutputHandler");
    f->wait = dlsym(vt, "VTDecompressionSessionWaitForAsynchronousFrames");
    f->invalidate = dlsym(vt, "VTDecompressionSessionInvalidate");
    f->hw_supported = dlsym(vt, "VTIsHardwareDecodeSupported");
    f->supplemental = dlsym(vt, "VTRegisterSupplementalVideoDecoderIfAvailable");
    f->pixel_format = dlsym(cv, "CVPixelBufferGetPixelFormatType");
    f->lock = dlsym(cv, "CVPixelBufferLockBaseAddress");
    f->unlock = dlsym(cv, "CVPixelBufferUnlockBaseAddress");
    f->planes = dlsym(cv, "CVPixelBufferGetPlaneCount");
    f->plane_base = dlsym(cv, "CVPixelBufferGetBaseAddressOfPlane");
    f->plane_row = dlsym(cv, "CVPixelBufferGetBytesPerRowOfPlane");
    f->plane_height = dlsym(cv, "CVPixelBufferGetHeightOfPlane");
    f->base = dlsym(cv, "CVPixelBufferGetBaseAddress");
    f->row = dlsym(cv, "CVPixelBufferGetBytesPerRow");
    f->height = dlsym(cv, "CVPixelBufferGetHeight");
    f->iosurface = dlsym(cv, "CVPixelBufferGetIOSurface");
    loaded = f->describe && f->block_create && f->sample_create && f->iso && f->session_create && f->decode && f->wait &&
             f->invalidate && f->pixel_format && f->lock && f->unlock && f->planes && f->plane_base && f->plane_row &&
             f->plane_height && f->base && f->row && f->height && f->iosurface;
    /* VP9 and AV1 may be supplemental decoders, made only for a process that asked (macOS 11, iPadOS 26.2). */
    if (loaded && f->supplemental) f->supplemental('vp09'), f->supplemental('av01');
}

int vtapi_load(void) {
    static pthread_once_t once = PTHREAD_ONCE_INIT;
    pthread_once(&once, load);
    return loaded;
}
