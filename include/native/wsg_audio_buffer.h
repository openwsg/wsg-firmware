#ifndef OPENWSG_NATIVE_AUDIO_BUFFER_H
#define OPENWSG_NATIVE_AUDIO_BUFFER_H
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
#define WSG_STATIC_ASSERT static_assert
#else
#define WSG_STATIC_ASSERT _Static_assert
#endif

/* OpenWSG V17 x86-64 interoperability profile. The caller retains ownership.
   Stride is in samples, not bytes. No capacity or implicit channel count here.
   The host record is mutable on Windows; input samples are read-only.
   Native Waves V17 WavesSoundBuf is 32 bytes (0x20) on both Windows and Linux
   (confirmed on WavesLib1_17.1.42, factory F6 Win64/Linux64, and SG17 server):
   bytes 0x10..0x1f are reserved/opaque host metadata. */
typedef struct WsgAudioBuffer {
    void *data;
    int32_t stride;
    int32_t format;
    uint64_t reserved[2];
} WsgAudioBuffer;
enum { WSG_PCM16=3, WSG_FLOAT32=4 };
/* Raw C processors retain the original host tag. SG17 has been observed
   passing contiguous float32 as tag 1; do not infer non-unit strides. */
static inline int32_t wsg_sample_format(const WsgAudioBuffer* lane){
#if defined(__linux__) && (defined(WSG_LINUX_XLMC_EXPERIMENTAL) || defined(WSG_LINUX_XLAV_EXPERIMENTAL) || \
    (defined(SF_DSP_ONLY) && !defined(SF_PROCESSOR)))
    if(lane->format==1 && lane->stride==1)return WSG_FLOAT32;
#endif
    return lane->format==WSG_FLOAT32 || lane->format==WSG_PCM16 ? lane->format : 0;
}
static inline int wsg_is_float32(const WsgAudioBuffer* lane){
    return wsg_sample_format(lane)==WSG_FLOAT32;
}
static inline WsgAudioBuffer wsg_normalized_lane(WsgAudioBuffer lane){
    lane.format=wsg_sample_format(&lane);
    return lane;
}
WSG_STATIC_ASSERT(sizeof(void*)==8 && sizeof(float)==4,"requires x86-64 float32");
WSG_STATIC_ASSERT(sizeof(WsgAudioBuffer)==32 && offsetof(WsgAudioBuffer,stride)==8 &&
                  offsetof(WsgAudioBuffer,format)==12,"invalid audio descriptor layout");
#endif
