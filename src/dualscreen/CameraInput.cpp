#include "CameraInput.h"
#include <memory>
DualscreenCameraInput::DualscreenCameraInput() { thread_=std::thread(&DualscreenCameraInput::Run,this); }
DualscreenCameraInput::~DualscreenCameraInput() {
    { std::lock_guard lock(mutex_); stop_=true; }
    ready_.notify_one(); thread_.join();
}
void DualscreenCameraInput::SetConnected(bool connected) {
    std::lock_guard lock(mutex_);
    if(connected==connected_) return;
    connected_=connected; ++generation_; frames_.clear(); picture_.clear(); width_=height_=0;
    waiting_key_=reset_=true; restart_=asked_=false;
}
void DualscreenCameraInput::Recover() {
    std::lock_guard lock(mutex_);
    ++generation_; frames_.clear(); waiting_key_=reset_=true; restart_=asked_=true;
}
bool DualscreenCameraInput::TakeRestart() {
    std::lock_guard lock(mutex_); bool value=restart_; restart_=false; return value;
}
void DualscreenCameraInput::Submit(std::vector<ds::ExternalCameraFrame> frames) {
    {
        std::lock_guard lock(mutex_); if(!connected_) return;
        for(auto& frame:frames) {
            if(frame.bytes.empty() || frame.bytes.size()>100000 || frames_.size()>=8) {
                ++generation_; frames_.clear(); waiting_key_=reset_=true; restart_=asked_=true; continue;
            }
            if(frame.keyframe) { waiting_key_=false; asked_=false; }
            if(waiting_key_) { if(!asked_) restart_=asked_=true; continue; }
            frames_.push_back(std::move(frame));
        }
    }
    ready_.notify_one();
}
bool DualscreenCameraInput::Picture(std::vector<uint8_t>& nv12,uint32_t& width,uint32_t& height) {
    std::lock_guard lock(mutex_);
    if(!connected_ || picture_.empty()) return false;
    nv12=picture_; width=width_; height=height_; return true;
}
void DualscreenCameraInput::Run() {
    std::unique_ptr<DualscreenCameraDecoder> decoder;
    for(;;) {
        std::unique_lock lock(mutex_);
        ready_.wait(lock,[this]{return stop_ || !frames_.empty();});
        if(stop_) return;
        auto frame=std::move(frames_.front()); frames_.pop_front();
        const auto generation=generation_; const bool reset=reset_ || frame.keyframe; reset_=false;
        lock.unlock();
        if(reset || !decoder) decoder=std::make_unique<DualscreenCameraDecoder>();
        const bool decoded=decoder->Decode(frame.bytes.data(),static_cast<uint32_t>(frame.bytes.size()));
        lock.lock();
        if(generation!=generation_) { decoder.reset(); continue; }
        if(decoded && decoder->GetWidth()==640 && decoder->GetHeight()==480) {
            picture_=decoder->GetNV12(); width_=decoder->GetWidth(); height_=decoder->GetHeight();
        } else {
            ++generation_; frames_.clear(); waiting_key_=reset_=true; restart_=asked_=true;
        }
    }
}
