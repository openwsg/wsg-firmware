#ifndef OPENWSG_WSG_BUFFER_CHECKS_H
#define OPENWSG_WSG_BUFFER_CHECKS_H
/* Optional C helpers for native descriptors. No ownership or audio copies.
   Capacity remains the caller's responsibility; these records have no length. */
#include "wsg_audio_buffer.h"
#include <string.h>

static inline float wsg_clean_sample_bits_(float x){
    uint32_t u,e;
    memcpy(&u,&x,sizeof(u));
    e=(u>>23)&0xFFu;
    u&=0u-(uint32_t)(e-1u<254u);
    memcpy(&x,&u,sizeof(x));
    return x;
}
static inline size_t wsg_sample_bytes(const WsgAudioBuffer* a){
    return wsg_is_float32(a)?sizeof(float):sizeof(int16_t);
}
static inline int wsg_lane_valid(const WsgAudioBuffer* a,uint32_t frames){
    if(!a->data || !frames || a->stride<=0 || a->stride>65536 ||
       !wsg_sample_format(a))return 0;
    const size_t width=wsg_sample_bytes(a);
    return (uintptr_t)a->data%width==0 &&
        ((size_t)(frames-1)*a->stride+1)*width<=UINTPTR_MAX-(uintptr_t)a->data;
}
static inline int wsg_disjoint(const WsgAudioBuffer* a,const WsgAudioBuffer* b,
                               uint32_t frames,int exact_alias){
    const uintptr_t x=(uintptr_t)a->data,y=(uintptr_t)b->data;
    const size_t wa=wsg_sample_bytes(a),wb=wsg_sample_bytes(b);
    const size_t sa=wa*a->stride,sb=wb*b->stride;
    if(x==y)return exact_alias && sa==sb && wa==wb;
    if(x+sa*(frames-1)+wa<=y || y+sb*(frames-1)+wb<=x)return 1;
    /* Permit interleaved channel lanes. Reject ambiguous partial overlap. */
    return wa==wb && sa==sb && (x>y?x-y:y-x)%sa!=0;
}
static inline int wsg_check_audio(const WsgAudioBuffer* in,unsigned ni,
                                  const WsgAudioBuffer* out,unsigned no,
                                  uint32_t frames,unsigned in_place_channels){
    if(!in || !out || !ni || !no || !frames || frames>65536)return 0;
    for(unsigned i=0;i<ni;i++)if(!wsg_lane_valid(in+i,frames))return 0;
    for(unsigned j=0;j<no;j++){
        if(!wsg_lane_valid(out+j,frames))return 0;
        for(unsigned i=0;i<ni;i++)
            if(!wsg_disjoint(out+j,in+i,frames,i==j && i<in_place_channels))return 0;
        for(unsigned i=0;i<j;i++)if(!wsg_disjoint(out+j,out+i,frames,0))return 0;
    }
    return 1;
}
static inline float wsg_load_sample(const WsgAudioBuffer* lane,uint32_t frame){
    const int32_t fmt=wsg_sample_format(lane);
    if(!fmt || !lane->data || lane->stride<=0)return 0.f;
    const size_t i=(size_t)frame*(size_t)lane->stride;
    const unsigned char* data=(const unsigned char*)lane->data;
    if(fmt==WSG_PCM16){
        int16_t sample;
        memcpy(&sample,data+i*sizeof(sample),sizeof(sample));
        return (float)sample/32768.f;
    }
    float x;
    memcpy(&x,data+i*sizeof(x),sizeof(x));
    return wsg_clean_sample_bits_(x);
}
static inline void wsg_store_sample(const WsgAudioBuffer* lane,uint32_t frame,float x){
    const int32_t fmt=wsg_sample_format(lane);
    if(!fmt || !lane->data || lane->stride<=0)return;
    const size_t i=(size_t)frame*(size_t)lane->stride;
    unsigned char* data=(unsigned char*)lane->data;
    x=wsg_clean_sample_bits_(x);
    if(fmt==WSG_FLOAT32){
        memcpy(data+i*sizeof(x),&x,sizeof(x));
    } else {
        const float scaled=x*32768.f;
        int16_t sample;
        if(scaled>=32767.f)sample=32767;
        else if(scaled<=-32768.f)sample=(int16_t)-32768;
        else sample=(int16_t)(scaled>=0.f?(scaled+0.5f):(scaled-0.5f));
        memcpy(data+i*sizeof(sample),&sample,sizeof(sample));
    }
}
#endif
