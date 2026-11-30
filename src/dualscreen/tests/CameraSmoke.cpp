#include "CameraInput.h"
#include <chrono>
#include <fstream>
#include <iostream>
#include <iterator>
#include <thread>
static bool close_to(int value,int expected) { return value>=expected-3 && value<=expected+3; }
int main(int argc,char** argv) {
    if(argc!=2) return 1;
    std::ifstream input(argv[1],std::ios::binary);
    std::vector<uint8_t> encoded((std::istreambuf_iterator<char>(input)),{});
    if(encoded.empty()) return 2;
    DualscreenCameraInput camera;
    camera.SetConnected(true); camera.Submit({ds::ExternalCameraFrame{0,true,encoded}});
    std::vector<uint8_t> picture; uint32_t width=0,height=0;
    const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    while(!camera.Picture(picture,width,height) && std::chrono::steady_clock::now()<deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    if(width!=640 || height!=480 || picture.size()!=640*480*3/2) { std::cerr<<"camera decode produced no VGA NV12 picture\n"; return 3; }
    if(!close_to(picture[240*640+320],81) || !close_to(picture[640*480+120*640+320],90) || !close_to(picture[640*480+120*640+321],240)) return 4;
    std::vector<uint8_t> target(384*240*3/2,0xcd);
    if(!dualscreen_copy_camera(picture,640,480,target.data(),static_cast<uint32_t>(target.size()),320,240,384)) return 5;
    if(!close_to(target[120*384+160],81) || !close_to(target[384*240+60*384+160],90) || !close_to(target[384*240+60*384+161],240) || target[383]!=16 || target[384*240+383]!=128) return 6;
    const auto before=target;
    if(dualscreen_copy_camera(picture,640,480,target.data(),10,320,240,384) || target!=before) return 7;
    if(dualscreen_copy_camera(picture,640,480,target.data(),static_cast<uint32_t>(target.size()),321,240,384) || target!=before) return 8;
    std::ifstream delta_file(std::string(argv[1])+".p",std::ios::binary);
    std::vector<uint8_t> delta((std::istreambuf_iterator<char>(delta_file)),{});
    if(delta.empty()) return 12;
    camera.Submit({ds::ExternalCameraFrame{1,false,delta}});
    const auto delta_deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
    do {
        camera.Picture(picture,width,height);
        if(close_to(picture[240*640+320],110)) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while(std::chrono::steady_clock::now()<delta_deadline);
    if(!close_to(picture[240*640+320],110)) return 13;
    camera.SetConnected(false);
    if(camera.Picture(picture,width,height)) return 9;
    if(!dualscreen_copy_camera({},0,0,target.data(),static_cast<uint32_t>(target.size()),320,240,384) || target[0]!=16 || target[384*240]!=128) return 10;
    camera.SetConnected(true); camera.Submit({ds::ExternalCameraFrame{1,false,encoded}});
    if(!camera.TakeRestart()) return 11; // An isolated P frame must request an independent picture.
    std::cout<<"Camera: real bare-slice reconstruction keyframe and dependent frame decoded through ih264d to NV12; pitch, resizing, bounds and disconnect checks passed\n";
}
