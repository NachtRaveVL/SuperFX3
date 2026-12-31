#include <algorithm>
#include <array>
#include <fstream>
#include <iterator>
#include "test_support.h"
#include "audio/fx3_audio_stream.h"
#include "video/fx3_video_stream.h"

namespace {
struct Source {
    std::vector<uint8_t> data;
    size_t offset = 0;
    bool mounted = true;
    bool found = true;
    unsigned opens = 0;
};
bool mount(void* ctx) { return static_cast<Source*>(ctx)->mounted; }
bool open(void* ctx, uint16_t asset) {
    auto& s = *static_cast<Source*>(ctx);
    ++s.opens;
    s.offset = 0;
    return s.found && asset == 0xFFFE;
}
int32_t read(void* ctx, uint8_t* data, uint32_t size) {
    auto& s = *static_cast<Source*>(ctx);
    const size_t n = std::min(size_t(size), s.data.size() - s.offset);
    std::copy_n(s.data.data()+s.offset, n, data);
    s.offset += n;
    return static_cast<int32_t>(n);
}
void close(void*) {}
Fx3AudioSource hooks(Source& s) { return {&s, open, read, close, mount}; }
std::array<std::atomic<uint8_t>, 128*1024> ram;
bool locked = false;
bool acquire() { if (locked) return false; locked = true; return true; }
void release() { locked = false; }
uint8_t audio(uint8_t r) { return fx3_audio_host_read(uint16_t(0x7F00+r)); }
void aw(uint8_t r, uint8_t v) { fx3_audio_host_write(uint16_t(0x7F00+r), v); }
uint8_t video(uint8_t r) { return fx3_video_host_read(uint16_t(0x7F40+r)); }
void vw(uint8_t r, uint8_t v) { fx3_video_host_write(uint16_t(0x7F40+r), v); }
void load(Source& s, const char* path) {
    std::ifstream f(path, std::ios::binary);
    s.data.assign(std::istreambuf_iterator<char>(f), {});
    test_require(!s.data.empty(), "diagnostic fixture missing");
}
}
int main(int argc, char** argv) {
    test_require(argc == 3, "diagnostic AV test needs both fixture paths");
    Source s;
    load(s, argv[1]);
    fx3_audio_init(hooks(s));
    aw(1, 0xFE); aw(2, 0xFF);
    s.mounted = false;
    aw(0,1); fx3_audio_task();
    test_require(audio(5) == uint8_t(Fx3AudioError::Unavailable) && s.opens == 0, "missing SD must skip audio");
    s.mounted = true; s.found = false;
    aw(0,1); fx3_audio_task();
    test_require(audio(5) == uint8_t(Fx3AudioError::OpenFailed), "mounted SD missing audio fixture must fail");
    s.found = true; aw(0,1);
    for (unsigned i=0; i<100 && audio(6)>=4; ++i) fx3_audio_task();
    const uint8_t ap = audio(6);
    test_require(ap<4, "diagnostic audio fixture failed to publish page");
    aw(8,0); aw(6,ap);
    const uint16_t address = uint16_t(0x6000 + unsigned(ap)*1024);
    test_require(fx3_audio_hdma_read(uint16_t(address+1)) == 0 &&
                 fx3_audio_hdma_read(uint16_t(address+2)) == 0x12 &&
                 fx3_audio_hdma_read(uint16_t(address+3)) == 0x34, "diagnostic audio bytes differ");
    aw(6,0xFF); aw(0,0); fx3_audio_task();
    test_require(audio(4) == uint8_t(Fx3AudioStatus::Idle), "diagnostic audio stop failed");
    load(s,argv[2]);
    fx3_video_init(hooks(s),ram.data(),acquire,release);
    vw(1,0xFE); vw(2,0xFF);
    s.mounted = false; vw(0,1); fx3_video_task();
    test_require(video(4) == uint8_t(Fx3VideoError::Unavailable) && !locked, "missing SD must skip video");
    s.mounted = true; s.found = false; vw(0,1); fx3_video_task();
    test_require(video(4) == uint8_t(Fx3VideoError::OpenFailed), "mounted SD missing video fixture must fail");
    vw(0,2); fx3_video_task();
    s.found = true; vw(0,1);
    for (unsigned i=0;i<100 && video(5)>=2;++i) fx3_video_task();
    const uint8_t vp=video(5);
    test_require(vp<2, "diagnostic video fixture failed to publish page");
    vw(5,vp);
    test_require(video(6)==vp && video(0xC)==32 && video(0xD)==0 &&
                 video(0xE)==0x40 && video(0xF)==0x07, "diagnostic video metadata differs");
    const size_t offset=0x10000u+size_t(vp)*0x8000u;
    test_require(ram[offset]==0x5A && ram[offset+1]==0xA5, "diagnostic video bytes differ");
    vw(5,0xFF); vw(0,2); fx3_video_task();
    test_require(!locked && video(3)==0, "diagnostic video release failed");
    std::puts("Diagnostic A/V fixtures and optional media: PASS");
}
