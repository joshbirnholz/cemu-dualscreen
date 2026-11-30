#pragma once
#include "CameraDecoder.h"
#include "core/external_frame_link.hpp"
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

// The camera's decoder runs away from the GPU/control socket and PPC callback.
// Neither camera latency nor a decoder restart can hold those threads up.
class DualscreenCameraInput {
public:
    DualscreenCameraInput();
    ~DualscreenCameraInput();
    void SetConnected(bool connected);
    void Submit(std::vector<ds::ExternalCameraFrame> frames);
    void Recover();
    bool TakeRestart();
    bool Picture(std::vector<uint8_t>& nv12,uint32_t& width,uint32_t& height);
private:
    void Run();
    std::mutex mutex_;
    std::condition_variable ready_;
    std::thread thread_;
    bool stop_=false,connected_=false,waiting_key_=true,reset_=true,restart_=false,asked_=false;
    uint64_t generation_=0;
    std::deque<ds::ExternalCameraFrame> frames_;
    std::vector<uint8_t> picture_;
    uint32_t width_=0,height_=0;
};

// CAMSurface is NV12, normally 640x480 with a 768-byte pitch. Initialize the
// padding too and reject inconsistent dimensions before touching guest RAM.
inline bool dualscreen_copy_camera(const std::vector<uint8_t>& src,uint32_t sw,uint32_t sh,
                                  uint8_t* dst,uint32_t size,uint32_t width,uint32_t height,uint32_t pitch) {
    if(!dst || !width || !height || width>640 || height>480 ||
       (width&1) || (height&1) || (pitch&1) || pitch<width || pitch>4096 ||
       static_cast<uint64_t>(pitch)*height*3/2>size) return false;
    const bool blank=src.empty() && !sw && !sh;
    if(!blank && (!sw || !sh || sw>640 || sh>480 || (sw&1) || (sh&1) ||
       src.size()!=static_cast<size_t>(sw)*sh*3/2)) return false;
    std::fill(dst,dst+pitch*height,16);
    std::fill(dst+pitch*height,dst+pitch*height*3/2,128);
    if(blank) return true;
    for(uint32_t y=0;y<height;++y) for(uint32_t x=0;x<width;++x)
        dst[y*pitch+x]=src[(y*sh/height)*sw+x*sw/width];
    for(uint32_t y=0;y<height/2;++y) for(uint32_t x=0;x<width/2;++x) {
        const uint32_t sy=y*(sh/2)/(height/2),sx=x*(sw/2)/(width/2);
        dst[pitch*height+y*pitch+x*2]=src[sw*sh+sy*sw+sx*2];
        dst[pitch*height+y*pitch+x*2+1]=src[sw*sh+sy*sw+sx*2+1];
    }
    return true;
}
