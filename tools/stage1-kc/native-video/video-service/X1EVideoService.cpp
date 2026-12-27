// SPDX-License-Identifier: BSD-2-Clause-Patent
//
// X1EVideoService.cpp — VideoToolbox decoder plug-in that lets VTDecoderXPCService
// (serving sandboxed browsers such as Safari & Chrome 159+) reach X1E's VPU33
// paravirtualized decoders without weakening process sandboxing.
//
// Adapted from yzddmr6/onepluspad-2pro-macos Sm8750VideoService.cpp.

#include <CoreFoundation/CoreFoundation.h>
#include <CoreMedia/CMFormatDescription.h>
#include <VideoToolbox/VTErrors.h>

typedef CFTypeRef VTVideoDecoderRef;

static const char *x1eVtIdForFourcc(CMVideoCodecType codecType)
{
    switch (codecType) {
    case 'avc1': return "com.x1e.videotoolbox.videodecoder.avc";
    case 'hvc1':
    case 'hev1': return "com.x1e.videotoolbox.videodecoder.hevc";
    case 'vp09': return "com.x1e.videotoolbox.videodecoder.vp9";
    case 'av01': return "com.x1e.videotoolbox.videodecoder.av1";
    default:     return nullptr;
    }
}

extern "C" {
extern const CFStringRef kVTVideoDecoderSpecification_DecoderID;
OSStatus VTSelectAndCreateVideoDecoderInstance(CMVideoCodecType codecType,
                                               CFAllocatorRef allocator,
                                               CFDictionaryRef specification,
                                               VTVideoDecoderRef *decoderOut);

OSStatus X1EVideoServiceCreateInstance(CMVideoCodecType codecType,
                                       CFAllocatorRef allocator,
                                       VTVideoDecoderRef *decoderOut)
{
    const char *vtId = x1eVtIdForFourcc(codecType);
    if (!vtId)
        return kVTCouldNotFindVideoDecoderErr;

    CFStringRef decoderId = CFStringCreateWithFormat(
        allocator, nullptr, CFSTR("paravirtualized:%s"), vtId);
    if (!decoderId)
        return kVTAllocationFailedErr;

    const void *key = kVTVideoDecoderSpecification_DecoderID;
    const void *value = decoderId;
    CFDictionaryRef spec = CFDictionaryCreate(
        allocator, &key, &value, 1,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFRelease(decoderId);
    if (!spec)
        return kVTAllocationFailedErr;

    OSStatus status = VTSelectAndCreateVideoDecoderInstance(
        codecType, allocator, spec, decoderOut);
    CFRelease(spec);
    return status;
}
}
