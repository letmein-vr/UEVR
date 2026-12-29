#include "../src/mods/vr/Appointments.hpp"
#include "../lua-api/lib/include/ScriptGcPacer.hpp"
#include "../lua-api/lib/include/ScriptMemory.hpp"
#include "mods/vr/QuadViews.hpp"
#include "mods/vr/QuadViewGaze.hpp"
#include "mods/vr/HiddenArea.hpp"
#include "mods/vr/SteadyCamera.hpp"
#include "mods/vr/HeldController.hpp"
#include "mods/vr/DlssPreset.hpp"
#include "mods/vr/FsrInput.hpp"
#include <deque>
#include <map>
#include <string>
#include "mods/vr/Stalker2QuadCode.hpp"
#include "mods/vr/UploadMemoryCode.hpp"
#include "mods/vr/FrameArrival.hpp"
#include "mods/vr/QuestChecksPace.hpp"
#include "mods/vr/RainPicturePlace.hpp"
#include "mods/vr/SpareMemoryRule.hpp"
#include "mods/vr/SameCamera.hpp"
#include "mods/vr/InnerSkip.hpp"
#include "mods/vr/SpeedTest.hpp"
#include "mods/vr/WarpChoice.hpp"
#include "mods/vr/FrameLock.hpp"
#include "mods/vr/SteamVrFrame.hpp"
#include "mods/vr/MenuWait.hpp"
#include "mods/vr/DxilViewPatch.hpp"
#include "mods/vr/DxilMaterialPatch.hpp"
#include "mods/vr/CpuTimes.hpp"
#include "mods/vr/UploadMemoryCopy.hpp"
#include "utility/ImageCodeRanges.hpp"
#include "utility/PageAccess.hpp"
#include "utility/MissingGamepad.hpp"
#include "../lua-api/lib/include/NameLookup.hpp"
#include <thread>
#undef near
#undef far
#include <fstream>
#include <iterator>
#include <memory>
#include <vector>

#include <cstdio>
#include <random>

using namespace uevr::quad_views;

static int failures{}, checks{};
#define EXPECT(condition) do { ++checks; if (!(condition)) { ++failures; std::printf("line %d: %s\n", __LINE__, #condition); } } while (0)

// Stands in for NVIDIA's parameter object. Only whole numbers are used.
struct FakeNgx final : NgxParameters {
    std::map<std::string, unsigned int> values{};
    void Set(const char*, unsigned long long) override {} void Set(const char*, float) override {} void Set(const char*, double) override {}
    void Set(const char* name, unsigned int v) override { values[name] = v; }
    void Set(const char*, int) override {} void Set(const char*, ID3D11Resource*) override {} void Set(const char*, ID3D12Resource*) override {} void Set(const char*, void*) override {}
    uint32_t Get(const char*, unsigned long long*) const override { return 0; } uint32_t Get(const char*, float*) const override { return 0; } uint32_t Get(const char*, double*) const override { return 0; }
    uint32_t Get(const char* name, unsigned int* v) const override { const auto i = values.find(name); if (i == values.end()) { return 0xBAD00000; } *v = i->second; return 1; }
    uint32_t Get(const char*, int*) const override { return 0; } uint32_t Get(const char*, ID3D11Resource**) const override { return 0; }
    uint32_t Get(const char*, ID3D12Resource**) const override { return 0; } uint32_t Get(const char*, void**) const override { return 0; }
    void Reset() override {}
};

static Matrix projection(double l, double r, double d, double u) {
    Matrix m{};
    m[0][0] = 2 / (r - l); m[1][1] = 2 / (u - d);
    m[2][0] = -(r + l) / (r - l); m[2][1] = -(u + d) / (u - d);
    m[2][3] = 1; m[3][2] = 10;
    return m;
}
struct Projected { double x, y, depth; };
static Projected project(const Matrix& m, const double (&p)[3], uint32_t w, uint32_t h) {
    double c[4]{};
    for (int i = 0; i < 4; ++i) { c[i] = p[0] * m[0][i] + p[1] * m[1][i] + p[2] * m[2][i] + m[3][i]; }
    return {(c[0] / c[3] + 1) * 0.5 * w, (1 - c[1] / c[3]) * 0.5 * h, c[2] / c[3]};
}

// The takeover of the depth and main passes against made-up engine objects.
static void test_paired_passes() {
    using namespace stalker2;
    struct Buffer { alignas(16) uint8_t object[256]{}; std::vector<uint8_t> bytes = std::vector<uint8_t>(6256); int references{1}; };
    std::vector<std::unique_ptr<Buffer>> buffers{};
    uint64_t next_address = 0x10000;
    std::vector<uint8_t> parameters(6256);
    for (size_t i = 0; i < parameters.size(); ++i) { parameters[i] = uint8_t(i * 7); }
    const auto make = [&](const uint8_t* from) {
        auto& b = *buffers.emplace_back(std::make_unique<Buffer>());
        std::memcpy(b.bytes.data(), from, b.bytes.size());
        set_field<uint32_t>(b.object, BUFFER_SIZE, 6256); set_field(b.object, BUFFER_CPU, b.bytes.data()); set_field(b.object, BUFFER_GPU, next_address += 0x2000); set_field(b.object, BUFFER_OFFSET, next_address % 65536);
        return static_cast<void*>(b.object);
    };
    const auto owner = [&](const void* object) -> Buffer* { for (auto& b : buffers) { if (b->object == object) { return b.get(); } } return nullptr; };
    std::vector<uint8_t> memory(VIEW_SIZE * 4);
    ViewArray views{memory.data(), 4};
    const auto view = [&](int i) { return memory.data() + i * VIEW_SIZE; };
    void* own[4]{};
    for (int i = 0; i < 4; ++i) {
        set_field<int32_t>(view(i), VIEW_STEREO_PASS, 1 + (i & 1)); set_field(view(i), VIEW_BUFFER, own[i] = make(parameters.data())); set_field(view(i), VIEW_PARAMETERS, parameters.data());
        const int32_t x = i / 2 * 640, y = i % 2 * 352; set_field(view(i), VIEW_RECT, ViewRect{x, y, x + 640, y + 352});
    }
    std::vector<PassGroup> pairs{}; std::vector<uint64_t> marks{}; std::vector<std::vector<uint8_t>> cameras{}; int drawn{}; bool fail_create{}, fail_mark{};
    const auto create = [&](void* v, const void* from) { // As the engine: put the new one in, let go of the old one.
        auto* const old = field<void*>(v, VIEW_BUFFER);
        auto* const made = make(static_cast<const uint8_t*>(from));
        if (fail_create) { set_field<uint64_t>(made, BUFFER_GPU, 0); }
        set_field(v, VIEW_BUFFER, made);
        if (old != nullptr) {
            auto* b = owner(old); EXPECT(b != nullptr); if (b == nullptr) { return; }
            --b->references;
            EXPECT(field<uint64_t>(old, BUFFER_GPU) < 0x1000000); // It must point at its own memory again by then.
        }
    };
    uint64_t next_mark = 0x1000000;
    const auto mark = [&](const PassGroup& p, size_t size) -> uint64_t {
        if (fail_mark) { return 0; }
        const auto* const camera = static_cast<const uint8_t*>(p.cameras[0]); pairs.push_back(p); cameras.emplace_back(camera, camera + size); return marks.emplace_back(next_mark += 0x2000);
    };
    int skipped{}; int32_t draws[4]{};
    void* used[4]{};
    const auto draw = [&] { ++drawn; skipped = 0; for (int i = 0; i < 4; ++i) { skipped |= field<uint8_t>(view(i), VIEW_SKIP_SECONDARY) << i; used[i] = field<void*>(view(i), VIEW_BUFFER); draws[i] = field<int32_t>(view(i), VIEW_MAIN_DRAWS); } };
    const auto intact = [&] { bool ok = true; for (int i = 0; i < 4; ++i) { ok &= field<void*>(view(i), VIEW_BUFFER) == own[i] && field<uint8_t>(view(i), VIEW_SKIP_SECONDARY) == 0 && owner(own[i])->references == 1; } return ok; };
    const auto reset = [&] { pairs.clear(); marks.clear(); cameras.clear(); drawn = 0; for (int i = 0; i < 4; ++i) { set_field<int32_t>(view(i), VIEW_MAIN_DRAWS, 100 + i); } };
    using R = PairedPass::Result;
    for (const auto pass : {Pass::DEPTH, Pass::MAIN}) {
        PairedPass paired{}; const bool main = pass == Pass::MAIN;
        const auto alive = [&] { int n{}; for (auto& b : buffers) { EXPECT(b->references == 0 || b->references == 1); n += b->references; } return n; };
        const int before = alive();
        for (int i = 0; i < 40; ++i) {
            reset();
            if (i == 20) { owner(own[0])->bytes[1234] ^= 0x55; } // The engine changed its own buffer after making it: the mark must follow.
            EXPECT(paired.run(&views, pass, create, mark, draw) == R::PAIRED && drawn == 1 && skipped == (main ? 0 : 0b1010) && intact() && pairs.size() == 2);
            EXPECT(draws[0] == 100 && draws[2] == 102 && draws[1] == (main ? 0 : 101) && draws[3] == (main ? 0 : 103));
            for (int eye = 0; eye < 2 && pairs.size() == 2; ++eye) {
                EXPECT(used[eye * 2] != own[eye * 2] && field<uint64_t>(used[eye * 2], BUFFER_GPU) == marks[eye] && field<const void*>(own[eye * 2 + 1], BUFFER_CPU) == pairs[eye].cameras[1] && pairs[eye].count == 2);
                EXPECT(cameras[eye] == owner(own[eye * 2])->bytes && pairs[eye].rects[0].left == eye * 640 && pairs[eye].rects[1].top == 352 && pairs[eye].pass == pass);
            }
        }
        EXPECT(alive() == before + 16); // The last eight pairs of extra buffers.
        // Nothing visible, or nothing to draw, in the left outer view: that eye is left to the engine.
        reset(); set_field<uint32_t>(view(0), VIEW_FLAGS, VIEW_FLAG_NOTHING_VISIBLE);
        EXPECT(paired.run(&views, pass, create, mark, draw) == R::PAIRED && pairs.size() == 1 && draws[1] == 101 && skipped == (main ? 0 : 0b1000) && intact());
        set_field<uint32_t>(view(0), VIEW_FLAGS, 0);
        if (main) { reset(); set_field<int32_t>(view(0), VIEW_MAIN_DRAWS, 0); EXPECT(paired.run(&views, pass, create, mark, draw) == R::PAIRED && pairs.size() == 1 && draws[1] == 101 && draws[3] == 0 && intact()); }
        // The second depth pass: only for an eye whose outer view asks for it.
        reset(); set_field<uint32_t>(view(0), VIEW_FLAGS, VIEW_FLAG_SECOND_DEPTH);
        if (!main) { EXPECT(paired.run(&views, Pass::SECOND_DEPTH, create, mark, draw) == R::PAIRED && skipped == 0b0010 && pairs.size() == 1 && intact()); }
        set_field<uint32_t>(view(0), VIEW_FLAGS, 0);
        // Anything but four views in the expected order passes through.
        for (const int count : {0, 1, 2, 3}) { reset(); views.num = count; EXPECT(paired.run(&views, pass, create, mark, draw) == R::NOT_OURS && skipped == 0 && draws[1] == 101 && pairs.empty() && intact()); }
        views.num = 4; set_field<int32_t>(view(3), VIEW_STEREO_PASS, 1);
        EXPECT(paired.run(&views, pass, create, mark, draw) == R::NOT_OURS && skipped == 0 && intact());
        set_field<int32_t>(view(3), VIEW_STEREO_PASS, 2);
        reset(); EXPECT(paired.run(nullptr, pass, create, mark, draw) == R::NOT_OURS && drawn == 1);
        // A buffer without an address, or no room for the mark: leave everything as it was, try again, and give up only if it never works.
        for (bool* const fail : {&fail_create, &fail_mark}) {
            PairedPass refused{}; reset(); *fail = true;
            EXPECT(refused.run(&views, pass, create, mark, draw) == R::REFUSED && drawn == 1 && skipped == 0 && draws[1] == 101 && pairs.empty() && !refused.broken() && refused.take_failure() && !refused.take_failure() && intact());
            *fail = false;
            reset(); EXPECT(refused.run(&views, pass, create, mark, draw) == R::PAIRED && pairs.size() == 2 && intact());
            *fail = true;
            for (uint32_t k = 0; k < PairedPass::GIVE_UP; ++k) { reset(); EXPECT(refused.run(&views, pass, create, mark, draw) == R::REFUSED && intact()); }
            *fail = false;
            reset(); EXPECT(refused.broken() && refused.run(&views, pass, create, mark, draw) == R::REFUSED && skipped == 0 && draws[1] == 101 && intact());
        }
    }
    // Two eyes, both primary: shared only when asked, the right one left out by the "nothing visible" flag, which is put back.
    set_field<int32_t>(view(1), VIEW_STEREO_PASS, 1); views.num = 2;
    for (const auto pass : {Pass::DEPTH, Pass::MAIN}) {
        PairedPass paired{}; const bool main = pass == Pass::MAIN; uint32_t hidden{};
        const auto look = [&] { draw(); hidden = field<uint32_t>(view(1), VIEW_FLAGS); };
        const uint32_t other = 0x40;
        set_field<uint32_t>(view(1), VIEW_FLAGS, other);
        reset(); EXPECT(paired.run(&views, pass, create, mark, look) == R::NOT_OURS && hidden == other && pairs.empty() && draws[1] == 101 && intact());
        for (int i = 0; i < 20; ++i) {
            reset(); EXPECT(paired.run(&views, pass, create, mark, look, true) == R::PAIRED && pairs.size() == 1 && drawn == 1 && skipped == 0 && intact());
            EXPECT(hidden == (main ? other : other | VIEW_FLAG_NOTHING_VISIBLE) && draws[1] == (main ? 0 : 101) && field<uint32_t>(view(1), VIEW_FLAGS) == other);
            EXPECT(pairs[0].cameras[1] == field<const void*>(own[1], BUFFER_CPU) && pairs[0].rects[0].top == 0 && pairs[0].rects[1].top == 352 && !paired.joined());
        }
        set_field<uint32_t>(view(1), VIEW_FLAGS, VIEW_FLAG_NOTHING_VISIBLE);
        reset(); EXPECT(paired.run(&views, pass, create, mark, look, true) == R::REFUSED && pairs.empty() && field<uint32_t>(view(1), VIEW_FLAGS) == VIEW_FLAG_NOTHING_VISIBLE && intact());
        set_field<uint32_t>(view(1), VIEW_FLAGS, 0);
    }
    views.num = 4; reset(); EXPECT(PairedPass{}.run(&views, Pass::DEPTH, create, mark, draw, true) == R::NOT_OURS);
    set_field<int32_t>(view(1), VIEW_STEREO_PASS, 2);
    // Four views whose first covers all: one group, the other three left out. If that cannot be, one group per eye.
    for (const auto pass : {Pass::DEPTH, Pass::MAIN}) {
        PairedPass paired{}; const bool main = pass == Pass::MAIN; uint32_t hidden[4]{};
        const auto look = [&] { draw(); for (int i = 0; i < 4; ++i) { hidden[i] = field<uint32_t>(view(i), VIEW_FLAGS); } };
        const uint32_t other = 0x40; set_field<uint32_t>(view(2), VIEW_FLAGS, other);
        for (int i = 0; i < 20; ++i) {
            reset(); EXPECT(paired.run(&views, pass, create, mark, look, true) == R::PAIRED && paired.joined() && pairs.size() == 1 && drawn == 1 && intact());
            EXPECT(skipped == (main ? 0 : 0b1010) && hidden[2] == (main ? other : other | VIEW_FLAG_NOTHING_VISIBLE) && hidden[0] == 0 && field<uint32_t>(view(2), VIEW_FLAGS) == other);
            EXPECT(draws[0] == 100 && draws[1] == (main ? 0 : 101) && draws[2] == (main ? 0 : 102) && draws[3] == (main ? 0 : 103) && pairs[0].count == 4 && used[0] != own[0] && used[2] == own[2]);
            for (int v = 0; v < 4; ++v) { EXPECT(pairs[0].cameras[v] == field<const void*>(own[v], BUFFER_CPU) && pairs[0].rects[v].left == (v / 2) * 640 && pairs[0].rects[v].top == (v % 2) * 352); }
            // Now and then not covered: a group per eye in between must not disturb it.
            if (i % 5 == 2) { reset(); EXPECT(paired.run(&views, pass, create, mark, draw) == R::PAIRED && !paired.joined() && pairs.size() == 2 && intact()); }
        }
        set_field<uint32_t>(view(2), VIEW_FLAGS, VIEW_FLAG_NOTHING_VISIBLE);
        reset(); EXPECT(paired.run(&views, pass, create, mark, look, true) == R::PAIRED && !paired.joined() && pairs.size() == 1 && pairs[0].count == 2 && field<uint32_t>(view(2), VIEW_FLAGS) == VIEW_FLAG_NOTHING_VISIBLE && intact());
        set_field<uint32_t>(view(2), VIEW_FLAGS, 0);
        fail_mark = true; reset(); EXPECT(paired.run(&views, pass, create, mark, look, true) == R::REFUSED && !paired.joined() && skipped == 0 && draws[1] == 101 && draws[2] == 102 && intact()); fail_mark = false;
        reset(); EXPECT(paired.run(&views, pass, create, mark, look, true) == R::PAIRED && paired.joined() && intact());
    }
    // The signatures of the indirect draws, reached from a buffer.
    uint8_t adapter[0x4E0]{}, device[0x20]{}; int a{}, b{}, m{};
    set_field<void*>(own[0], BUFFER_DEVICE, device); set_field<void*>(device, DEVICE_ADAPTER, adapter);
    EXPECT(draw_signatures(own[0])[0] == nullptr);
    set_field<void*>(adapter, ADAPTER_DRAW, &a); set_field<void*>(adapter, ADAPTER_DRAW_INDEXED, &b); set_field<void*>(adapter, ADAPTER_DRAW_MESH, &m);
    EXPECT((draw_signatures(own[0]) == std::array<void*, 3>{&a, &b, &m}));
}

int main(int argc, char** argv) {
    test_paired_passes();
    { // The pace with OFXR-Bridge's frame generation off: fast frames come one per step, slow ones wait for nothing, a late one is no reason to hurry.
        constexpr int64_t STEP = 11'111'111;
        Appointments pace{};
        int64_t now = 1'000'000'000, last = pace.next(now, STEP);
        EXPECT(last == now);
        const auto begun = last;
        for (int i = 0; i < 900; ++i) { now = last + 7'000'000 + i % 5 * 500'000; const auto at = pace.next(now, STEP); EXPECT(at >= now && at - last >= STEP * 99 / 100 && at - last <= STEP); last = at; }
        const double rate = 900e9 / double(last - begun);
        EXPECT(rate > 90 && rate < 91);
        for (int i = 0; i < 50; ++i) { now = last + 14'000'000; last = pace.next(now, STEP); EXPECT(last == now); }
        now = last + 90'000'000; last = pace.next(now, STEP); EXPECT(last == now); // A long frame,
        for (int i = 0; i < 5; ++i) { const auto at = pace.next(last + 2'000'000, STEP); EXPECT(at - last >= STEP * 99 / 100); last = at; } // and no burst after it.
        // Frames of the headset's own length with a late one now and then: the delay wears off, so none is held back for good.
        int64_t held{}, due = last;
        for (int i = 0; i < 2000; ++i) { due += STEP; const auto ready = due + (i % 50 == 0 ? 3'000'000 : 0), at = pace.next(ready, STEP); if (i % 50 == 49) { held = std::max(held, at - ready); } }
        EXPECT(held < 500'000);
        pace.forget(); EXPECT(pace.next(5, STEP) == 5);
    }
    { // Copies out of upload memory: every length and alignment, nothing written past the end.
        alignas(64) uint8_t from[400]{}, to[400]{};
        for (size_t i = 0; i < sizeof(from); ++i) { from[i] = uint8_t(i * 7 + 3); }
        for (size_t start : {0, 16, 5}) for (size_t shift : {0, 3}) for (size_t size = 0; size <= 300; ++size) {
            std::memset(to, 0xEE, sizeof(to));
            copy_from_upload(to + shift, from + start, size);
            EXPECT(std::memcmp(to + shift, from + start, size) == 0 && to[shift + size] == 0xEE);
        }
    }
    { // The program's own code is known after one question; data, the edge of the code and other modules never are.
        // Spare memory is kept only while there is plenty of both kinds, and its code is never guessed at.
        {
            using Rule = uevr::quad_views::SpareMemoryRule;
            EXPECT(Rule::plenty(12ull << 30, 20ull << 30) && Rule::plenty(Rule::FREE, Rule::PROMISED));
            EXPECT(!Rule::plenty(Rule::FREE - 1, 64ull << 30) && !Rule::plenty(64ull << 30, Rule::PROMISED - 1) && !Rule::plenty(0, 0));
            const std::array<uint8_t, 17> start{0x41, 0x57, 0x41, 0x56, 0x56, 0x57, 0x55, 0x53, 0x48, 0x83, 0xEC, 0x28, 0x89, 0xCB, 0x48, 0x83, 0x3D};
            const std::array<uint8_t, 24> end{0x48, 0x8B, 0x01, 0x48, 0x8B, 0x40, 0x70, 0x89, 0xDA, 0x48, 0x83, 0xC4, 0x28, 0x5B, 0x5D, 0x5F, 0x5E, 0x41, 0x5E, 0x41, 0x5F, 0x48, 0xFF, 0xE0};
            std::vector<uint8_t> code(1000, 0x41);
            EXPECT(!Rule::find(code) && !Rule::find({}) && !Rule::find(std::span{code}.first(183)));
            const auto put = [&](size_t at) { std::ranges::copy(start, code.begin() + at); std::ranges::copy(end, code.begin() + at + 0x9F); };
            put(1000 - 183); EXPECT(Rule::find(code) == 1000 - 183);
            put(5); EXPECT(!Rule::find(code)); // Two.
            code[1000 - 1] = 0; EXPECT(Rule::find(code) == 5);
        }
        // The rain picture's place: snapped to its points, ahead of the camera, the same until the next point is reached.
        {
            using Place = uevr::quad_views::RainPicturePlace;
            const double level[]{0, 0, 0}, east[]{0, 90, 0}, down[]{-90, 0, 0};
            const double at[]{1010.0, -1990.0, 0}; // Not on a line of the grid.
            const auto north = Place::of(at, level, 25, 256);
            EXPECT(north.x == std::floor(40.4 + 0.85 * 128) * 25 && north.y == -2000.0);
            const auto turned = Place::of(at, east, 25, 256);
            EXPECT(turned.x == 1000.0 && turned.y == std::floor(-79.6 + 0.85 * 128) * 25);
            EXPECT(Place::of(at, down, 25, 256).x == 1000.0);
            int changes{};
            auto last = north;
            for (int i = 1; i <= 1000; ++i) { const double moved[]{1010.0 + i * 0.5, -1990.0, 0}; const auto now = Place::of(moved, level, 25, 256); if (!(now == last)) { ++changes; EXPECT(now.x == last.x + 25); } last = now; }
            EXPECT(changes == 20);
            for (const int cm : {1, 7, 25, 50, 100, 333}) { for (const int points : {128, 256, 1024, 2048}) { EXPECT(Place::point_cm(float(1.0 / double(float(points) * float(cm) * 0.5f)), points) == cm); } }
            EXPECT(Place::point_cm(0, 256) == 0 && Place::point_cm(-1, 256) == 0 && Place::point_cm(1, 0) == 0 && Place::point_cm(0.013f, 256) == 0);
        }
        // A gamepad that is not there is asked for once a second, one that is there every time.
        {
            utility::MissingGamepad pads{};
            const utility::MissingGamepad::Clock::time_point start{std::chrono::hours(1)};
            int asked{};
            bool there{};
            const auto ask = [&](uint32_t, XINPUT_STATE* out) -> uint32_t { ++asked; *out = {}; if (!there) { return ERROR_DEVICE_NOT_CONNECTED; } out->dwPacketNumber = 7; return ERROR_SUCCESS; };
            const auto get = [&](int ms, uint32_t user = 0) { XINPUT_STATE state{}; state.dwPacketNumber = 99; const auto result = pads.get_state(user, &state, start + std::chrono::milliseconds(ms), ask); return std::pair{result, state.dwPacketNumber}; };
            const auto gone = std::pair<uint32_t, DWORD>{ERROR_DEVICE_NOT_CONNECTED, 0}, here = std::pair<uint32_t, DWORD>{ERROR_SUCCESS, 7};
            for (int ms = 0; ms < 1000; ms += 10) { EXPECT(get(ms) == gone); }
            EXPECT(asked == 1);
            EXPECT(get(500, 1) == gone && asked == 2); // Each gamepad on its own.
            there = true;
            EXPECT(get(999) == gone && get(1000) == here && get(1001) == here && asked == 4);
            there = false;
            EXPECT(get(1002) == gone && get(1003) == gone && asked == 5); // Unplugged: noticed at once.
            EXPECT(get(1004, 77) == gone && get(1005, 77) == gone && asked == 7);
        }
        // Names as Lua holds them: each answer is the one of its own class and name, however many share a slot.
        {
            using Lookup = lua::utility::NameLookup<uint64_t, 64>;
            Lookup lookup{};
            int looked{};
            const auto real = [&](uintptr_t owner, std::wstring_view name) { ++looked; return owner * 31 + std::hash<std::wstring_view>{}(name); };
            std::mt19937 random{5};
            for (int i = 0; i < 20000; ++i) {
                const auto owner = 0x10000 + 16 * uintptr_t(random() % 9);
                std::string name(1 + random() % Lookup::LONGEST, 'a');
                for (auto& c : name) { c = char('a' + random() % 2); }
                if (random() % 2) { name.resize((std::min)(name.size(), size_t(1 + random() % 4))); }
                EXPECT(Lookup::fits(reinterpret_cast<void*>(owner), name));
                const auto got = lookup.get(reinterpret_cast<void*>(owner), name, [&](std::wstring_view wide) { return real(owner, wide); });
                EXPECT(got == owner * 31 + std::hash<std::wstring_view>{}(std::wstring(name.begin(), name.end())));
            }
            looked = 0;
            for (int i = 0; i < 50; ++i) { lookup.get(&lookup, "RelativeLocation", [&](std::wstring_view wide) { return real(1, wide); }); }
            EXPECT(looked == 1);
            try { lookup.get(&looked, "RelativeLocation", [](std::wstring_view) -> uint64_t { throw 1; }); EXPECT(false); } catch (int) {}
            EXPECT(lookup.get(&looked, "RelativeLocation", [&](std::wstring_view wide) { return real(2, wide); }) == 62 + std::hash<std::wstring_view>{}(L"RelativeLocation"));
            EXPECT(!Lookup::fits(nullptr, "a") && !Lookup::fits(&lookup, "") && !Lookup::fits(&lookup, std::string(48, 'a')) && Lookup::fits(&lookup, std::string(47, 'a')) && !Lookup::fits(&lookup, "\xC3\xA9") && !Lookup::fits(&lookup, std::string_view("a\0b", 3)));
        }
        // The quick way to ask for a page's protection never says yes where the slow one says no.
        {
            using Access = utility::PageAccess;
            auto* const pages = static_cast<uint8_t*>(VirtualAlloc(nullptr, 6 * 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE));
            const auto at = reinterpret_cast<uintptr_t>(pages);
            EXPECT(!Access::protection(at, 8)); // Never touched: not in memory yet, so the slow way is asked.
            for (int i = 0; i < 6; ++i) { pages[i * 4096] = 1; }
            EXPECT(Access::readable(at, 8) && Access::writable(at, 8) && !Access::executable(at, 8) && Access::writable(at + 4090, 12));
            DWORD old{};
            VirtualProtect(pages + 4096, 4096, PAGE_READONLY, &old);
            EXPECT(Access::readable(at + 4096, 4096) && !Access::writable(at + 4096, 1) && !Access::readable(at + 4090, 12)); // Two kinds: not known.
            VirtualProtect(pages + 2 * 4096, 4096, PAGE_READWRITE | PAGE_GUARD, &old);
            EXPECT(!Access::readable(at + 2 * 4096, 1) && !Access::writable(at + 2 * 4096, 1));
            MEMORY_BASIC_INFORMATION region{};
            VirtualQuery(pages + 2 * 4096, &region, sizeof(region));
            EXPECT((region.Protect & PAGE_GUARD) != 0); // And asking did not use the guard up.
            VirtualProtect(pages + 3 * 4096, 4096, PAGE_NOACCESS, &old);
            VirtualProtect(pages + 4 * 4096, 4096, PAGE_EXECUTE_READ, &old);
            EXPECT(!Access::readable(at + 3 * 4096, 1) && Access::executable(at + 4 * 4096, 1) && Access::readable(at + 4 * 4096, 1) && !Access::writable(at + 4 * 4096, 1));
            VirtualFree(pages, 0, MEM_RELEASE);
            EXPECT(!Access::readable(at, 1) && !Access::readable(0, 8) && !Access::readable(8, 8) && !Access::readable(~uintptr_t{0} - 3, 8) && !Access::readable(at, 0));
            EXPECT(Access::executable(reinterpret_cast<uintptr_t>(&GetCurrentProcessId), 1) && Access::readable(reinterpret_cast<uintptr_t>("text"), 4));
        }
        utility::ImageCodeRanges code{GetModuleHandleW(nullptr)};
        const auto own = reinterpret_cast<uintptr_t>(&test_paired_passes), other = reinterpret_cast<uintptr_t>(GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "Sleep"));
        static int data{};
        MEMORY_BASIC_INFORMATION region{};
        VirtualQuery(reinterpret_cast<void*>(own), &region, sizeof(region));
        const auto end = reinterpret_cast<uintptr_t>(region.BaseAddress) + region.RegionSize;
        EXPECT(code.contains(own, 1) && code.count() == 1 && code.contains(end - 16, 16) && code.count() == 1);
        EXPECT(!code.contains(end - 16, 17) && !code.contains(reinterpret_cast<uintptr_t>(&data), 1) && !code.contains(other, 1));
        EXPECT(!code.contains(0, 1) && !code.contains(own, 0) && !code.contains(own, SIZE_MAX) && code.count() == 1);
    }
    { // The shader patch: what it must leave alone or refuse. Real shaders are checked by tools/view-instancing-probe.
        const auto shader = [](const char* model, const char* body, const char* semantic) {
            return std::string{"target triple = \"dxil-ms-dx\"\n"} + body + "!dx.shaderModel = !{!0}\n!dx.entryPoints = !{!1}\n!0 = !{!\"ps\", i32 6, i32 " + model +
                "}\n!1 = !{void ()* @main, !\"main\", !2, null, null}\n!2 = !{!3, null, null}\n!3 = !{!4}\n!4 = !{i32 0, !\"A\", i8 9, i8 " + semantic + "}\n";
        };
        const char read[] = "  %1 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 0, i32 undef)\n", depth[] = "  %1 = call float @dx.op.loadInput.f32(i32 4, i32 0, i32 0, i8 2, i32 undef)\n";
        const auto good = dxil::patch_pixel_shader(shader("6", read, "3"));
        EXPECT(good.error == nullptr && good.reads == 1 && good.text.find("%1 = select i1") != std::string::npos && good.text.find("i64 2097152") != std::string::npos);
        for (const auto& same : {shader("6", read, "0"), shader("6", depth, "3")}) {
            const auto r = dxil::patch_pixel_shader(same);
            EXPECT(r.error == nullptr && r.reads == 0 && r.text == same);
        }
        EXPECT(dxil::patch_pixel_shader(shader("5", read, "3")).error != nullptr);
        EXPECT(dxil::patch_pixel_shader(shader("6", "  %1 = call i32 @dx.op.viewID.i32(i32 138)\n", "3")).error != nullptr);
        EXPECT(dxil::patch_pixel_shader("").error != nullptr);
    }
    // A Nanite material's compute shader reads the camera of the view its pixel lies in.
    {
        const auto shader = [](const std::string& early, const std::string& late, const char* model = "cs") {
            return std::string{"target triple = \"dxil-ms-dx\"\n%hostlayout.View = type { [1563 x float] }\ndefine void @MainCS() {\n"
                "  %1 = call %dx.types.Handle @dx.op.createHandleFromBinding(i32 217, %dx.types.ResBind { i32 0, i32 0, i32 0, i8 2 }, i32 0, i1 false)  ; a comment\n"
                "  %2 = call %dx.types.Handle @dx.op.annotateHandle(i32 216, %dx.types.Handle %1, %dx.types.ResourceProperties { i32 13, i32 6252 })\n"
                "  %3 = call %dx.types.CBufRet.i32 @dx.op.cbufferLoadLegacy.i32(i32 59, %dx.types.Handle %9, i32 0)\n"} + early +
                "  %4 = phi i32 [ %81, %58 ], [ %89, %83 ]\n  %5 = phi i32 [ %82, %58 ], [ %91, %83 ]\n  %6 = phi i32 [ %71, %58 ], [ %93, %83 ]\n" + late +
                "  call void @dx.op.textureStore.f32(i32 67, %dx.types.Handle %12, i32 %4, i32 %5, i32 undef, float 1.0, float 1.0, float 1.0, float 0.0, i8 15)\n  ret void\n}\n"
                "!1 = !{!\"" + model + "\", i32 6, i32 6}\n!2 = !{i32 0, %hostlayout.View* undef, !\"\", i32 0, i32 0, i32 1, i32 6252, null}\n";
        };
        const std::string read = "  %7 = call %dx.types.CBufRet.f32 @dx.op.cbufferLoadLegacy.f32(i32 59, %dx.types.Handle %2, i32 35)\n";
        const auto good = dxil::patch_material_shader(shader("", read));
        EXPECT(good.error == nullptr && good.reads == 1);
        // The view is worked out after the last phi, for three more views, and moves the read.
        const auto phi = good.text.find("%6 = phi"), rect = good.text.find("%qv.1.rect = "), moved = good.text.find("%qv.row0 = add i32 35, %qv.3.base");
        EXPECT(phi < rect && rect < moved && moved != std::string::npos && good.text.find("%dx.types.Handle %2, i32 %qv.row0)") != std::string::npos);
        EXPECT(good.text.find("%dx.types.Handle %2, i32 665)") != std::string::npos && good.text.find("%dx.types.Handle %2, i32 1689)") != std::string::npos); // 512 * view + 153
        EXPECT(good.text.find("sub i32 %4, %qv.2.left") != std::string::npos && good.text.find("sub i32 %5, %qv.2.top") != std::string::npos);
        EXPECT(good.text.find("ResourceProperties { i32 13, i32 30828 }") != std::string::npos && good.text.find("%qv.Cameras* undef, !\"\", i32 0, i32 0, i32 1, i32 30828, null}") != std::string::npos);
        const auto none = shader("", "");
        EXPECT(dxil::patch_material_shader(none).reads == 0 && dxil::patch_material_shader(none).error == nullptr && dxil::patch_material_shader(none).text == none);
        EXPECT(dxil::patch_material_shader(shader(read, "")).error != nullptr);          // Before its pixel is known.
        EXPECT(dxil::patch_material_shader(shader("", read, "ps")).error != nullptr);
        EXPECT(dxil::patch_material_shader(shader("", "  %7 = call i32 @other(%dx.types.Handle %2)\n")).error != nullptr);
        EXPECT(dxil::patch_material_shader("").error != nullptr);
    }
    // One Nanite pass for all views is told by results that name the same buffers.
    {
        std::vector<uint8_t> results(4 * stalker2::RASTER_RESULT_SIZE);
        struct { const void* data; int32_t num, max; } list{results.data(), 4, 4};
        for (int i = 0; i < 4; ++i) { std::memset(results.data() + i * stalker2::RASTER_RESULT_SIZE, 7, stalker2::RASTER_RESULT_SHARED); results[i * stalker2::RASTER_RESULT_SIZE + stalker2::RASTER_RESULT_SHARED] = uint8_t(i); }
        EXPECT(stalker2::one_raster_result(&list, 4) && stalker2::one_raster_result(&list, 2) && !stalker2::one_raster_result(&list, 5) && !stalker2::one_raster_result(nullptr, 2));
        results[3 * stalker2::RASTER_RESULT_SIZE + 56] = 8;
        EXPECT(!stalker2::one_raster_result(&list, 4) && stalker2::one_raster_result(&list, 3));
    }
    // The order the engine's PRIMARY/SECONDARY pairing depends on: an inner view directly follows its own outer view.
    for (uint32_t view = 0; view < VIEW_COUNT; ++view) {
        EXPECT(eye_of(view) < 2 && view_of(eye_of(view), is_inner(view)) == view);
        if (is_inner(view)) { EXPECT(!is_inner(view - 1) && eye_of(view - 1) == eye_of(view)); }
    }
    {
        const auto grid = make_layout(2560, 2720, 50);
        for (uint32_t eye = 0; eye < 2; ++eye) {
            const auto outer = grid.rect(view_of(eye, false)), inner = grid.rect(view_of(eye, true));
            EXPECT(outer.x == int32_t(eye * grid.view_w) && outer.y == 0);
            EXPECT(inner.x == outer.x && inner.y == int32_t(grid.view_h));
        }
    }

    // Layout: at 50% the four views always fit UEVR's own target, for awkward sizes too.
    for (uint32_t w = 1000; w < 4200; w += 37) for (uint32_t h = 1000; h < 4200; h += 53) {
        const auto layout = make_layout(w, h, 50);
        EXPECT(layout.fits_stereo_target() && layout.view_w % GRID == 0 && layout.view_h % GRID == 0);
        EXPECT(layout.pixel_share() <= 0.5f && layout.pixel_share() > 0.46f);
    }
    EXPECT(!make_layout(3200, 3200, 60).fits_stereo_target());
    // Different sizes for the sharp area and the surroundings, either one the larger: no two views overlap, all fit.
    for (uint32_t w = 1000; w < 4200; w += 371) for (uint32_t h = 1000; h < 4200; h += 533) for (uint32_t in = 35; in <= 50; ++in) for (uint32_t out = 25; out <= 50; ++out) {
        const auto l = make_layout(w, h, in, out);
        EXPECT(l.fits_stereo_target());
        for (uint32_t a = 0; a < VIEW_COUNT; ++a) {
            const auto x = l.rect(a);
            EXPECT(x.w == (is_inner(a) ? l.view_w : l.outer_w) && x.x >= 0 && x.y >= 0 && x.x + x.w <= w * 2 && x.y + x.h <= h);
            for (uint32_t b = a + 1; b < VIEW_COUNT; ++b) { const auto y = l.rect(b); EXPECT(x.x + int32_t(x.w) <= y.x || y.x + int32_t(y.w) <= x.x || x.y + int32_t(x.h) <= y.y || y.y + int32_t(y.h) <= x.y); }
        }
    }
    EXPECT(std::abs(make_layout(2560, 2720, 42, 35).pixel_share() - 0.29f) < 0.01f);
    EXPECT(make_layout(3200, 3200, 5).view_w == make_layout(3200, 3200, 25).view_w);
    const auto layout = make_layout(2560, 2720, 50);
    for (uint32_t a = 0; a < VIEW_COUNT; ++a) {
        const auto x = layout.rect(a);
        EXPECT(x.x >= 0 && x.y >= 0 && x.x + x.w <= layout.target_w() && x.y + x.h <= layout.target_h());
        for (uint32_t b = 0; b < a; ++b) {
            const auto y = layout.rect(b);
            EXPECT(x.x >= int32_t(y.x + y.w) || y.x >= int32_t(x.x + x.w) || x.y >= int32_t(y.y + y.h) || y.y >= int32_t(x.y + x.h));
        }
    }

    // A point must land on the same place of the eye, at the same depth, in the outer and in the inner view.
    std::mt19937 random{7};
    const auto between = [&](double a, double b) { return std::uniform_real_distribution<double>{a, b}(random); };
    for (int i = 0; i < 20000; ++i) {
        const auto m = projection(between(-1.6, -0.6), between(0.6, 1.6), between(-1.5, -0.6), between(0.6, 1.5));
        EXPECT(usable(m));
        const Rect window{int32_t(between(0, 1280)), int32_t(between(0, 1360)), layout.view_w, layout.view_h};
        const auto inner = window_projection(m, window, layout.eye_w, layout.eye_h);
        EXPECT(usable(inner));
        const double p[3]{between(-500, 500), between(-500, 500), between(5, 5000)};
        const auto whole = project(m, p, layout.eye_w, layout.eye_h), part = project(inner, p, window.w, window.h);
        EXPECT(std::abs(whole.x - (part.x + window.x)) < 1e-6 * (1 + std::abs(whole.x)));
        EXPECT(std::abs(whole.y - (part.y + window.y)) < 1e-6 * (1 + std::abs(whole.y)));
        EXPECT(whole.depth == part.depth);
        const Point tangents{float(between(-0.5, 0.5)), float(between(-0.5, 0.5))};
        const auto back = pixel_to_tangents(tangents_to_pixel(tangents, m, layout.eye_w, layout.eye_h), m, layout.eye_w, layout.eye_h);
        EXPECT(std::abs(back.x - tangents.x) < 1e-5 && std::abs(back.y - tangents.y) < 1e-5);
        const double ahead[3]{tangents.x * 100.0, tangents.y * 100.0, 100};
        const auto pixel = tangents_to_pixel(tangents, m, layout.eye_w, layout.eye_h);
        const auto seen = project(m, ahead, layout.eye_w, layout.eye_h);
        EXPECT(std::abs(pixel.x - seen.x) < 0.01 && std::abs(pixel.y - seen.y) < 0.01);
    }
    const auto m = projection(-1.2, 1.0, -1.1, 0.9);
    EXPECT(window_projection(m, {0, 0, layout.eye_w, layout.eye_h}, layout.eye_w, layout.eye_h) == m);
    // The angles told to the headset for a part of the eye are those its projection was made of, cropped picture or not.
    for (const Rect& window : {Rect{0, 0, layout.eye_w, layout.eye_h}, Rect{100, 60, layout.view_w, layout.view_h}, Rect{int32_t(layout.eye_w - layout.view_w), 0, layout.view_w, layout.view_h}}) {
        const auto lens = window_projection(m, window, layout.eye_w, layout.eye_h);
        const std::array<double, 4> bounds{0.1, 0.95, 0.05, 0.9};
        const auto tan_x = [&](double p) { return (p * 2 - 1 - m[2][0]) / m[0][0]; };
        const auto tan_y = [&](double p) { return (1 - p * 2 - m[2][1]) / m[1][1]; };
        const auto got = part_tangents({tan_x(bounds[0]), tan_x(bounds[1]), tan_y(bounds[2]), tan_y(bounds[3])}, bounds, window, layout.eye_w, layout.eye_h);
        const std::array<double, 4> want{(-1 - lens[2][0]) / lens[0][0], (1 - lens[2][0]) / lens[0][0], (1 - lens[2][1]) / lens[1][1], (-1 - lens[2][1]) / lens[1][1]};
        for (int i = 0; i < 4; ++i) { EXPECT(std::fabs(got[i] - want[i]) < 1e-9); }
    }

    // The window: on the gaze, still under noise, inside the picture, and safe with a bad sample.
    WindowPlacer placer;
    const auto first = placer.place(layout, {1300, 1400});
    EXPECT(std::abs(first.x + first.w / 2.0 - 1300) <= GRID && std::abs(first.y + first.h / 2.0 - 1400) <= GRID);
    for (int i = 0; i < 200; ++i) {
        const auto next = placer.place(layout, {float(first.x + first.w / 2.0 + between(-7, 7)), float(first.y + first.h / 2.0 + between(-7, 7))});
        EXPECT(next.x == first.x && next.y == first.y);
    }
    for (const Point far : {Point{-9000, -9000}, Point{9000, 9000}, Point{-50, 9000}, Point{NAN, 5}, Point{INFINITY, 5}}) {
        const auto r = placer.place(layout, far);
        EXPECT(r.x >= 0 && r.y >= 0 && r.x + r.w <= layout.eye_w && r.y + r.h <= layout.eye_h);
    }
    placer.reset();
    const auto corner = placer.place(layout, {9000, 9000});
    EXPECT(corner.x + corner.w == layout.eye_w && corner.y + corner.h == layout.eye_h);

    // The gaze: nothing before a sample, held through a blink, gliding ahead, and never jumping back out of it.
    GazeFilter gaze;
    EXPECT(gaze.update(false, {1, 1}, 0).x == 0);
    EXPECT(gaze.update(true, {0.4f, -0.2f}, 10).x == 0.4f);
    EXPECT(gaze.update(false, {}, 150).x == 0.4f);
    const auto gliding = gaze.update(false, {}, 315);
    EXPECT(gliding.x > 0.15f && gliding.x < 0.25f);
    EXPECT(std::abs(gaze.update(true, {0.4f, -0.2f}, 326).x - gliding.x) < 0.05f);
    EXPECT(std::abs(gaze.update(true, {0.4f, -0.2f}, 1000).x - 0.4f) < 0.001f);
    EXPECT(gaze.update(false, {}, 2000).x == 0);
    EXPECT(gaze.update(true, {NAN, 0}, 2010).x == 0);

    // The blend: whole in the middle, nothing outside, no step at the edge, no fade at the picture's own edge.
    const Rect middle{640, 688, 1280, 1360};
    EXPECT(inner_weight({1280, 1360}, middle, 2560, 2720) == 1);
    EXPECT(inner_weight({639.5f, 1360}, middle, 2560, 2720) == 0 && inner_weight({1920.5f, 1360}, middle, 2560, 2720) == 0);
    EXPECT(inner_weight({640.5f, 1360}, middle, 2560, 2720) < 0.01f && inner_weight({1919.5f, 1360}, middle, 2560, 2720) < 0.01f);
    float last = 0;
    for (float x = 640.5f; x < 800; ++x) { const float now = inner_weight({x, 1360}, middle, 2560, 2720); EXPECT(now >= last && now - last < 0.01f); last = now; }
    EXPECT(inner_weight({0.5f, 0.5f}, {0, 0, 1280, 1360}, 2560, 2720) == 1);

    // Nothing runs until every requirement is met.
    {
        Requirements r{true, true, true, true, true, true, true, true, true};
        EXPECT(r.missing() == nullptr);
        for (bool Requirements::* flag : {&Requirements::supported_game, &Requirements::native_stereo, &Requirements::headset,
                 &Requirements::view_states, &Requirements::single_pass, &Requirements::lumen, &Requirements::sun_shadows,
                 &Requirements::hair, &Requirements::compositor}) {
            r.*flag = false; EXPECT(r.missing() != nullptr); r.*flag = true;
        }
        EXPECT(Requirements{}.missing() != nullptr);
    }
    // A frame: decided once, camera reused by the inner view only within the frame, and the outer picture untouched.
    {
        Frame frame;
        EXPECT(!frame.active(0));
        EXPECT(frame.begin(5, true, 2560, 2720, 50, 50) && frame.begin(5, false, 2560, 2720, 50, 50) && frame.active(5) && !frame.active(6));
        EXPECT(frame.pose(1) == nullptr);
        frame.set_pose(0, {{1, 2, 3}, {4, 5, 6}});
        EXPECT(frame.pose(1) != nullptr && frame.pose(1)->location[2] == 3 && frame.pose(1)->rotation[0] == 4);
        EXPECT(frame.pose(2) == nullptr && frame.pose(3) == nullptr);
        EXPECT(frame.projection(0, m, {0.3f, 0.1f}) == m && frame.projection(2, m, {0.3f, 0.1f}) == m);
        const auto inner = frame.projection(3, m, {0.3f, 0.1f});
        EXPECT(usable(inner) && inner[0][0] > m[0][0] * 1.9 && inner == window_projection(m, frame.window(1), 2560, 2720));
        const double ahead[3]{30, 10, 100};
        const auto seen = project(inner, ahead, frame.layout().view_w, frame.layout().view_h);
        EXPECT(std::abs(seen.x - frame.layout().view_w / 2.0) <= GRID && std::abs(seen.y - frame.layout().view_h / 2.0) <= GRID);
        EXPECT(frame.projection(1, Matrix{}, {}) == Matrix{});
        EXPECT(!frame.begin(6, false, 2560, 2720, 50, 50) && !frame.active(6) && frame.pose(1) == nullptr);
        EXPECT(!frame.begin(7, true, 2560, 2720, 60, 60)); // Would not fit UEVR's target.
    }

    // The gaze layer: each eye through its own angles, and nothing at all from a sample that is not good.
    {
        GazeLayerSnapshot good{};
        good.abi = GAZE_LAYER_ABI; good.status = GAZE_LAYER_READY; good.view_count = 2;
        for (int eye = 0; eye < 2; ++eye) {
            auto& v = good.views[eye];
            v.fov_left = std::atan(eye ? -1.0f : -1.2f); v.fov_right = std::atan(eye ? 1.2f : 1.0f);
            v.fov_up = std::atan(0.9f); v.fov_down = std::atan(-1.1f);
            v.center_u = 0.5f; v.center_v = 0.25f;
        }
        const auto t = layer_tangents(good, 5);
        EXPECT(t && std::abs((*t)[0].x + 0.1f) < 1e-5 && std::abs((*t)[1].x - 0.1f) < 1e-5 && std::abs((*t)[0].y - 0.4f) < 1e-5);
        EXPECT(!layer_tangents(good, 100) && !layer_tangents(good, -1) && !layer_tangents(good, NAN));
        const auto refused = [&](auto change) { auto s = good; change(s); return !layer_tangents(s, 5); };
        EXPECT(refused([](auto& s) { s.abi = 3; }) && refused([](auto& s) { s.status &= ~(1u << 5); }) && refused([](auto& s) { s.view_count = 1; }));
        EXPECT(refused([](auto& s) { s.views[1].center_u = NAN; }) && refused([](auto& s) { s.views[0].center_v = 1.5f; }) && refused([](auto& s) { s.views[1].fov_left = s.views[1].fov_right = 0; }));
    }

    // Finding the game's code: made-up code here, and the real file when its path is given.
    {
        namespace s2 = stalker2;
        std::vector<uint8_t> code(400, 0xCC);
        const auto put = [&](size_t at, std::initializer_list<uint8_t> bytes) { std::copy(bytes.begin(), bytes.end(), code.begin() + at); };
        put(10, {0x83, 0x79, 0x10, 0x03, 0x0F, 0x8D, 180, 0, 0, 0});           // Jumps to 200.
        put(200, {0x48, 0x8B, 0x49, 0x08, 0x48, 0x8B, 0x09, 0x80, 0xB9, 0xF9, 0x1C, 0, 0, 0});
        put(40, {0x83, 0x79, 0x10, 0x03, 0x0F, 0x8D, 250, 0, 0, 0});           // The same, but to code that does not test the flag.
        put(60, {0x83, 0x79, 0x10, 0x03, 0x0F, 0x8D, 0xFF, 0xFF, 0xFF, 0x7F}); // Out of the code.
        const auto gates = s2::find_lumen_gates(code);
        EXPECT(gates.size() == 1 && gates[0] == 13);
        EXPECT(!s2::find_clipmap_lookup(code));
        std::copy(s2::CLIPMAP_LOOKUP.begin(), s2::CLIPMAP_LOOKUP.end(), code.begin() + 100);
        EXPECT(s2::find_clipmap_lookup(code) == 100);
        std::copy(s2::CLIPMAP_LOOKUP.begin(), s2::CLIPMAP_LOOKUP.end(), code.begin() + 300);
        EXPECT(!s2::find_clipmap_lookup(code)); // Two of them: do not guess.

        // How early pictures reach the headset.
        {
            uevr::quad_views::ArrivalCounts counts{};
            constexpr int64_t MS = 1000000, PERIOD = 11111111;
            for (int64_t i = 1; i <= 100; ++i) {
                const auto display = i * PERIOD + 1000 * MS;
                counts.waited(display, display - 15 * MS);
                counts.arrived(display, PERIOD, display - 5 * MS, i <= 4 ? display + MS : display - 4 * MS); // Four came after their time.
            }
            EXPECT(counts.started(100 * PERIOD + 1000 * MS) == 100 * PERIOD + 985 * MS && !counts.started(PERIOD + 1000 * MS) && !counts.started(7)); // The last sixteen.
            counts.arrived(0, PERIOD, 1, 1); // No time known: not counted.
            EXPECT(counts.frames() == 100);
            const auto text = counts.text();
            EXPECT(text.find("100 frames of 11.1 ms") == 0 && text.find("start 15.0 / 15.0 / 15.0") != text.npos && text.find("handed over 5.0 / 5.0 / 5.0") != text.npos);
            EXPECT(text.find("finished 4.0 / 4.0 / -1.0") != text.npos && text.find("less than 1.0 ms left: 4.0%") != text.npos && text.find("less than 5.0 ms left: 100.0%") != text.npos);
            EXPECT(counts.frames() == 0);
            counts.arrived(5000 * MS, PERIOD, 4990 * MS, std::nullopt); // A picture nobody waited for, and the card did not answer.
            EXPECT(counts.text().find("start ?, handed over 10.0 / 10.0 / 10.0, finished ? ms") != std::string::npos);
        }

        // Quest checks: a round about every 33 ms at any frame rate, never more time than the game gives, none left out.
        for (const double frame : {1 / 240.0, 1 / 90.0, 1 / 60.0, 1 / 45.0, 1 / 30.0, 1 / 20.0}) {
            for (const int32_t items : {1, 7, 550, 3000}) {
                uevr::quad_views::QuestChecksPace pace{};
                std::vector<int> age(items);
                size_t next{};
                int oldest{};
                double most{};
                for (int f = 0; f < 600; ++f) {
                    const auto each = 7.0 * (1.0 + 0.5 * ((f / 37) % 3)); // Ticks a check: some moments are slower.
                    const auto limit = pace.slice(9000);
                    EXPECT(limit > 0 && limit <= 9000);
                    for (auto& a : age) { ++a; }
                    uint32_t count{};
                    for (double t = 0.0; t <= double(limit) && count < uint32_t(items); t += each) { oldest = f > 60 ? (std::max)(oldest, age[next]) : 0; age[next] = 0; next = (next + 1) % items; ++count; }
                    pace.done(items, count, int64_t(count * each), frame);
                    if (f > 60) { most += count; }
                }
                if (items == 3000) { continue; } // More than the game's own limit allows: only that limit counts.
                const auto rounds = 1.0 / 30.0 / frame;
                EXPECT(oldest <= std::ceil(rounds) * 1.6 + 1);
                EXPECT(most / 539.0 <= items); EXPECT(items < 100 || rounds <= 1.0 || most / 539.0 < items / rounds * 1.15 + 1);
                EXPECT(rounds > 1.0 || oldest == 1); // Slow frames: all of them, as in the game.
            }
        }
        {
            uevr::quad_views::QuestChecksPace pace{};
            EXPECT(pace.slice(9000) == 9000 && pace.slice(0) == 0 && pace.slice(-1) == -1);
            pace.done(550, 550, 3900, 1 / 90.0);
            EXPECT(pace.slice(0) == 0 && pace.slice(-1) > 0 && pace.slice(-1) < 1500 && pace.slice(100) == 100);
            pace.done(0, 0, 0, 1 / 90.0);
            EXPECT(pace.slice(9000) == 9000);
            pace.done(550, 550, 3900, 0.0); // The first frame after a load: nothing to go by yet.
            EXPECT(pace.slice(9000) == 9000);
            std::vector<uint8_t> text(700, 0x41);
            const uint8_t start[]{0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x56, 0x57, 0x55, 0x53, 0x48, 0x81, 0xEC, 0xE8, 1, 0, 0}, list[]{0x8B, 0x71, 0x50, 0xC6, 0x41, 0x70, 1, 0x85, 0xF6, 0x0F, 0x8E}, limit[]{0x49, 0x8B, 0x45, 8, 0x48, 0x83, 0xF8, 0xFF};
            const auto put = [&](size_t at) { std::copy(std::begin(start), std::end(start), text.begin() + at); std::copy(std::begin(list), std::end(list), text.begin() + at + 0x40); std::copy(std::begin(limit), std::end(limit), text.begin() + at + 0x7A); };
            EXPECT(!uevr::quad_views::QuestChecksPace::find(text));
            put(101);
            EXPECT(uevr::quad_views::QuestChecksPace::find(text) == 101);
            put(400);
            EXPECT(!uevr::quad_views::QuestChecksPace::find(text));
        }

        // The camera's answer: only for the very same question, and never into the next frame.
        {
            using Same = uevr::quad_views::SameCamera;
            Same same{};
            std::array<uint8_t, Same::ANSWER> made{}, got{};
            for (size_t i = 0; i < made.size(); ++i) { made[i] = uint8_t(i * 7); }
            Same::Asked asked{}; asked.player = &same; asked.size = {1920, 1080}; asked.part = {0, 0, 1, 1}; asked.view[95] = 3;
            EXPECT(!same.find(asked, got.data()));
            same.keep(asked, made.data(), 1);
            EXPECT(same.find(asked, got.data()) == uint8_t(1) && got == made);
            for (int change = 0; change < 8; ++change) {
                auto other = asked;
                switch (change) {
                case 0: other.player = nullptr; break; case 1: other.window = &same; break; case 2: other.controller = &same; break; case 3: other.camera = &same; break;
                case 4: other.size[1] = 1081; break; case 5: other.part[2] = 0.5; break; case 6: other.view[0] ^= 1; break; case 7: other.view[95] ^= 1; break;
                }
                got.fill(9);
                EXPECT(!same.find(other, got.data()) && got[0] == 9 && got.back() == 9);
            }
            same.new_frame();
            EXPECT(!same.find(asked, got.data()));
            std::array<double, 43> one{}, two{};
            one[10] = 1.0; two = one;
            EXPECT(Same::difference(one.data(), two.data()) == 0.0);
            two[3] = 5.0; EXPECT(Same::difference(one.data(), two.data()) == 0.0);
            two[10] = 1.25; EXPECT(Same::difference(one.data(), two.data()) == 0.25);
            two[40] = 1.0; EXPECT(Same::difference(one.data(), two.data()) > 1e8);
            two = one; two[20] = std::nan(""); EXPECT(Same::difference(one.data(), two.data()) > 1e8);
            std::vector<uint8_t> text(200, 0x48);
            const uint8_t call[]{0x48, 0x8B, 0x01, 0x4C, 0x89, 0xFA, 0x41, 0xB9, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x90, 0x78, 0x03, 0, 0, 0x66, 0x44, 0x0F, 0x28};
            EXPECT(!Same::find_calls(text));
            std::copy(std::begin(call), std::end(call), text.begin() + 178); // At the very end.
            EXPECT(!Same::find_calls(text)); // Only one of the two.
            auto other = std::to_array(call);
            other[3] = 0x48; other[5] = 0xDA;
            std::copy(other.begin(), other.end(), text.begin() + 60);
            const auto both = Same::find_calls(text);
            EXPECT(both && both->visible == 190 && both->on_screen == 72);
            std::copy(std::begin(call), std::end(call), text.begin() + 20);
            EXPECT(!Same::find_calls(text));
            const auto bytes = Same::call_to(0x140000001ull, 0x140001006ull);
            const std::array<uint8_t, 6> expected{0xE8, 0, 0x10, 0, 0, 0x90};
            EXPECT(bytes && *bytes == expected);
            EXPECT(!Same::call_to(0x140000000ull, 0x240000000ull));
        }

        // How long the game keeps empty upload blocks.
        {
            using Upload = uevr::quad_views::UploadMemoryCode;
            std::vector<uint8_t> text(600, 0x90);
            const auto call = [&](size_t at, uint32_t frames, size_t target) {
                text[at] = 0xBA; std::memcpy(&text[at + 1], &frames, 4); text[at + 5] = 0xE8;
                const auto jump = int32_t(int64_t(target) - int64_t(at + 10)); std::memcpy(&text[at + 6], &jump, 4);
            };
            const auto function = [&](size_t at) {
                std::copy(Upload::CLEAN_UP.begin(), Upload::CLEAN_UP.end(), text.begin() + at);
                const uint8_t lock[]{0x48, 0x8D, 0x9F, 0xC0, 0, 0, 0}, big[]{0x48, 0x8D, 0x8F, 0xE8, 0, 0, 0};
                std::copy(std::begin(lock), std::end(lock), text.begin() + at + 22); std::copy(std::begin(big), std::end(big), text.begin() + at + 38);
            };
            call(300, 20, 100);
            EXPECT(!Upload::find(text)); // No such function.
            function(100);
            EXPECT(Upload::find(text) == 301);
            call(400, 21, 100); call(420, 20, 101); // Another number, another function.
            EXPECT(Upload::find(text) == 301);
            call(440, 20, 100);
            EXPECT(!Upload::find(text)); // Two calls: do not guess.
            call(440, 0, 0); function(500);
            EXPECT(!Upload::find(text)); // Two functions: the same.
            EXPECT(Upload::frames_for(8ull << 30, 20) == Upload::KEEP_FRAMES && Upload::frames_for(1ull << 30, Upload::KEEP_FRAMES) == 20);
            EXPECT(Upload::frames_for(2ull << 30, 20) == 20 && Upload::frames_for(2ull << 30, Upload::KEEP_FRAMES) == Upload::KEEP_FRAMES); // In between: as it is.
        }

        // A view gets a sun mask of its own, and the finished one stays for the view it was made for.
        std::array<void*, 6> clipmap{};
        int masks[2]{};
        clipmap[2] = &masks[0]; clipmap[3] = &masks[1]; clipmap[4] = &masks;
        bool hidden{};
        s2::with_own_sun_mask(clipmap.data(), [&] { hidden = clipmap[2] == nullptr && clipmap[3] == nullptr && clipmap[4] == &masks; });
        EXPECT(hidden && clipmap[2] == &masks[0] && clipmap[3] == &masks[1] && clipmap[4] == &masks);

        // The hair's round of lights: each view's ordinary sun shadow is projected once a frame, never left out without hair.
        std::vector<uint8_t> haired(0xD000), bald(0xD000);
        haired[0xCAD8] = 1;
        int first_map{}, second_map{};
        s2::SunMaskRounds rounds{};
        rounds.begin_frame();
        EXPECT(!rounds.is_repeat(haired.data(), &first_map, 0, true) && !rounds.is_repeat(haired.data(), &first_map, 0, false)); // In advance is another matter.
        EXPECT(rounds.is_repeat(haired.data(), &first_map, 0, false) && !rounds.is_repeat(haired.data(), &first_map, 1, false)); // The hair's own is always wanted.
        EXPECT(!rounds.is_repeat(haired.data(), &second_map, 0, false));
        EXPECT(!rounds.is_repeat(bald.data(), &first_map, 0, false) && !rounds.is_repeat(bald.data(), &first_map, 0, false));
        rounds.begin_frame();
        EXPECT(!rounds.is_repeat(haired.data(), &first_map, 0, false));

        // An inner view finds its own eye's outer view, and nothing else does.
        std::array<std::array<uint8_t, 0x1800>, 4> views{};
        std::array<void*, 4> pointers{};
        std::array<uint8_t, 0x20> family{};
        const auto set = [](auto& object, size_t offset, auto value) { std::memcpy(object.data() + offset, &value, sizeof(value)); };
        for (int i = 0; i < 4; ++i) {
            pointers[i] = views[i].data();
            set(views[i], s2::VIEW_FAMILY, (void*)family.data());
            set(views[i], s2::VIEW_STEREO_PASS, int32_t(is_inner(i) ? 2 : 1));
            set(views[i], s2::VIEW_PRIMARY_INDEX, int32_t(view_of(eye_of(i), false)));
        }
        set(family, s2::FAMILY_VIEWS, (void*)pointers.data());
        set(family, s2::FAMILY_VIEW_COUNT, int32_t(4));
        EXPECT(s2::outer_view_of(pointers[1]) == pointers[0] && s2::outer_view_of(pointers[3]) == pointers[2]);
        EXPECT(!s2::outer_view_of(pointers[0]) && !s2::outer_view_of(pointers[2]) && !s2::outer_view_of(nullptr));
        set(views[3], s2::VIEW_PRIMARY_INDEX, int32_t(-1));
        EXPECT(!s2::outer_view_of(pointers[3]));
        // Two views of one eye, for the frame warp, are the same pair. Ordinary stereo's two are apart, and stay as they were.
        set(family, s2::FAMILY_VIEW_COUNT, int32_t(2));
        EXPECT(s2::outer_view_of(pointers[1]) == pointers[0] && s2::is_outer_quad_view(pointers[0]) && !s2::is_outer_quad_view(pointers[1]));
        set(views[1], s2::VIEW_PLACE, 6.4);
        EXPECT(!s2::outer_view_of(pointers[1]) && !s2::is_outer_quad_view(pointers[0]) && !s2::has_quad_views(pointers[0]));
    }
    // Lens effects go from all four views, and from no other number of views.
    for (const int count : {1, 2, 3, 4}) {
        namespace s2 = stalker2;
        std::vector<uint8_t> data(4 * s2::VIEW_SIZE);
        for (int i = 0; i < 4; ++i) { for (const auto offset : s2::VIEW_LENS_EFFECTS) { s2::set_field(data.data() + i * s2::VIEW_SIZE, offset, i == 3 ? 1.0e9f : 0.4f); } }
        const s2::ViewArray views{data.data(), count};
        EXPECT(s2::remove_lens_effects(&views) == (count == 4 ? 9 : 0));
        for (int i = 0; i < 4; ++i) { for (const auto offset : s2::VIEW_LENS_EFFECTS) { EXPECT(s2::field<float>(data.data() + i * s2::VIEW_SIZE, offset) == (i == 3 ? 1.0e9f : count == 4 ? 0.0f : 0.4f)); } }
        EXPECT(s2::remove_lens_effects(nullptr) == 0);
    }
    EXPECT(stalker2::extra_halvings(2.857f) == 2 && stalker2::extra_halvings(2.0f) == 1 && stalker2::extra_halvings(1.0f) == 0 && stalker2::extra_halvings(0.0f) == 0);
    // The game's full-screen effects are found by the shape of their list, whatever lies around it.
    {
        namespace s2 = stalker2;
        std::vector<uint64_t> room(64), object(8);
        auto* const data = reinterpret_cast<uint8_t*>(room.data());
        const auto block = [&](size_t at, float weight, uint32_t length, int32_t place) {
            s2::set_field(data, at, weight); s2::set_field(data, at + 12, length); s2::set_field(data, at + 16, uint32_t(4));
            if (length == s2::POST_NODE) { s2::set_field(data, at + 24, (void*)object.data()); s2::set_field(data, at + 24 + s2::POST_PLACE, place); }
            return at + 24 + length;
        };
        const size_t end = block(block(block(0, 1.0f, s2::POST_NODE, 0), 0.5f, 40, 0), 0.0f, s2::POST_NODE, 1);
        const auto list = s2::read_post_materials(data, end);
        EXPECT(list && list->size() == 2 && (*list)[0].material == object.data() && *(*list)[0].place == 0 && *(*list)[1].place == 1);
        *(*list)[1].place = s2::POST_NOWHERE;
        EXPECT(*(*s2::read_post_materials(data, end))[1].place == s2::POST_NOWHERE);
        EXPECT(!s2::read_post_materials(data, end - 4) && s2::read_post_materials(data, 0)->empty());
        std::vector<uint8_t> view(s2::VIEW_SIZE);
        const auto yes = [](const void* p, size_t) { return p != nullptr; };
        EXPECT(!s2::find_post_materials(view.data(), yes));
        const auto put = [&](size_t at, void* p, int32_t num, int32_t max) { s2::set_field(view.data(), at, p); s2::set_field(view.data(), at + 8, num); s2::set_field(view.data(), at + 12, max); };
        std::vector<uint8_t> noise(256, 0x7f);
        put(0x2600, noise.data(), 256, 256); put(0x28F0, data, int32_t(end), 512);
        EXPECT(s2::find_post_materials(view.data(), yes) == std::optional<size_t>{0x28F0});
        EXPECT(!s2::find_post_materials(view.data(), [](const void*, size_t) { return false; }));
        s2::set_field(data, 0, 2.0f);
        EXPECT(!s2::find_post_materials(view.data(), yes));
        EXPECT(s2::shades_view_edges("MaterialInstanceDynamic /Engine/Transient.MID_MI_PP_Crouch_34") && s2::shades_view_edges("MID_MI_PP_VignetteDown_1") && !s2::shades_view_edges("MID_MI_PP_Deapth_Color_4"));
    }
    // Which kind of frame warp: a pretended headset at 90, the card's work per frame for the fast kind, the sharp one 1.27 times that.
    {
        struct Run { double late{}, sharp{}; int changes{}; };
        struct Pretend {
            WarpChoice choice{}; double now{1000}, card{}; bool halved{};
            Run run(double seconds, double fast, double cpu = 5, double counted = 1.0, double hitch_every = 0) {
                Run out{}; int frames{}; const double end = now + seconds * 1000; double next = now + hitch_every;
                while (now < end) {
                    const double work = fast * (choice.sharp() ? 1.27 : 1.0), need = std::max(work, cpu);
                    double took = std::max(1.0, std::ceil(need / 11.111 - 1e-9)) * 11.111;
                    if (hitch_every > 0 && now > next) { took += 45; next = now + hitch_every; }
                    now += took; card += work * counted; ++frames;
                    out.late += took > 12; out.sharp += choice.sharp();
                    out.changes += choice.frame(now, card, took > 12 ? 22.222 : 11.111).has_value();
                }
                out.late /= frames; out.sharp /= frames; return out;
            }
        };
        Pretend light; auto r = light.run(20, 5.0);
        EXPECT(r.changes == 1 && light.choice.sharp() && r.late == 0 && r.sharp > 0.8); // Room: up after three seconds, and stays.
        r = light.run(20, 8.8); EXPECT(!light.choice.sharp() && r.changes == 1 && r.late < 0.005); // Too much for the sharp kind: down within a few frames.
        r = light.run(20, 5.0); EXPECT(light.choice.sharp() && r.changes == 1 && r.late == 0);     // And up again.
        Pretend full; r = full.run(60, 8.0); EXPECT(r.changes == 0 && r.late == 0);                // Never tried where it cannot fit.
        Pretend edge; r = edge.run(300, 7.0, 5, 0.75); // The counter sees three quarters of the work: it would fit by the counter, and does (8.9 ms).
        EXPECT(edge.choice.sharp() && r.changes == 1 && r.late == 0);
        Pretend blind; r = blind.run(300, 9.2, 5, 0.6); // It sees so little that the sharp kind looks cheap, but it takes 11.7 ms: learnt from few tries.
        std::printf("  switching: card half unseen %d changes in 5 minutes, %.2f%% of frames late\n", r.changes, 100 * r.late);
        EXPECT(r.changes <= 14 && r.late < 0.005);
        Pretend processor; r = processor.run(60, 5.0, 13); EXPECT(!processor.choice.sharp() && r.changes <= 1); // Always late for the processor's sake: the sharp kind is not tried.
        Pretend hitches; r = hitches.run(120, 5.0, 5, 1.0, 5000); EXPECT(hitches.choice.sharp() && r.changes == 1); // A single long frame now and then changes nothing.
        Pretend swing; int changes{}; double late{}; for (int i = 0; i < 30; ++i) { r = swing.run(2, i % 2 ? 6.4 : 8.2); changes += r.changes; late += r.late / 30; }
        EXPECT(changes <= 4 && late < 0.01); // Looking to and fro does not make it go to and fro.
        swing.choice.reset(); EXPECT(!swing.choice.sharp());
    { // The card's time: this program's counter falls back and then stands still; another engine's old count must not take over.
        CardClock clock{}; double ours{500000}, all{900000};
        const auto run = [&](int frames, double work, bool counts) { const double a = clock.ours(); for (int i = 0; i < frames; ++i) { ours += counts ? work : 0; all += work + 0.8; clock.read(0, ours, all); clock.read(1, 700000.0, 700000.0); clock.finish(); } return (clock.ours() - a) / frames; };
        run(1, 7, true);
        EXPECT(std::fabs(run(900, 7, true) - 7) < 0.01 && !clock.stands_in());
        ours = 100;
        EXPECT(std::fabs(run(900, 7, true) - 7) < 0.05 && !clock.stands_in());
        run(200, 7, false);
        EXPECT(clock.stands_in() && std::fabs(run(900, 7, false) - 7.8) < 0.01);
        run(200, 7, true); EXPECT(!clock.stands_in() && std::fabs(run(900, 7, true) - 7) < 0.01);
        Pretend none; const auto r = none.run(120, 7.5, 5, 0.0); EXPECT(r.changes <= 6 && r.late < 0.004); // No reading at all.
    }
    }
    // The frame warp's frames. Both sharp areas: one eye's pair, then the other eye's inner view; the eyes take turns.
    for (const bool both : {false, true}) {
        Frame frame;
        uint32_t before = 9;
        for (uint32_t n = 1; n <= 4; ++n) {
            EXPECT(frame.begin(n, true, 2688, 2688, 40, 32, true, both) && frame.one_eye() && frame.both_centres() == both && frame.view_count() == (both ? 3u : 2u));
            const auto eye = eye_of(frame.view(0));
            EXPECT(eye != before && frame.view(0) == view_of(eye, false) && frame.view(1) == view_of(eye, true) && frame.drawn().eye == eye && frame.drawn().both_centres == both);
            before = eye;
            if (both) { EXPECT(frame.view(2) == view_of(eye ^ 1, true)); }
            // No two views on top of each other, all inside the target.
            for (uint32_t i = 0; i < frame.view_count(); ++i) {
                const auto a = frame.rect(frame.view(i));
                EXPECT(a.x >= 0 && a.y >= 0 && a.x + a.w <= 2688 * 2 && a.y + a.h <= 2688);
                for (uint32_t k = 0; k < i; ++k) { const auto b = frame.rect(frame.view(k)); EXPECT(a.x + int(a.w) <= b.x || b.x + int(b.w) <= a.x || a.y + int(a.h) <= b.y || b.y + int(b.h) <= a.y); }
            }
        }
        EXPECT(frame.begin(9, true, 2688, 2688, 40, 32) && !frame.both_centres() && frame.view_count() == 4);
    }
    // Three views: the first two are a pair, the third is nobody's partner and no outer view.
    {
        namespace s2 = stalker2;
        std::array<std::vector<uint8_t>, 3> views{}; std::array<void*, 3> list{}; std::vector<uint8_t> family(0x100);
        s2::set_field(family.data(), s2::FAMILY_VIEWS, (void*)list.data()); s2::set_field(family.data(), s2::FAMILY_VIEW_COUNT, int32_t(3));
        for (int i = 0; i < 3; ++i) {
            views[i].resize(s2::VIEW_SIZE); list[i] = views[i].data();
            s2::set_field(views[i].data(), s2::VIEW_FAMILY, (void*)family.data());
            s2::set_field(views[i].data(), s2::VIEW_STEREO_PASS, int32_t(i == 1 ? 2 : 1));
            s2::set_field(views[i].data(), s2::VIEW_PRIMARY_INDEX, int32_t(i == 1 ? 0 : i));
        }
        s2::set_field(views[2].data(), s2::VIEW_PLACE, 6.4);
        EXPECT(s2::has_quad_views(list[0]) && s2::outer_view_of(list[1]) == list[0] && s2::outer_view_of(list[2]) == nullptr && s2::outer_view_of(list[0]) == nullptr);
        EXPECT(s2::is_outer_quad_view(list[0]) && !s2::is_outer_quad_view(list[1]) && !s2::is_outer_quad_view(list[2]));
        s2::set_field(views[1].data(), s2::VIEW_PLACE, 1.0);
        EXPECT(!s2::has_quad_views(list[0]));
    }
    // The frame presented, from two counts that are now and then late. Pairs of (shown, started), and what must come out (-1: seen before).
    {
        struct Step { uint32_t shown, started; int64_t frame; };
        const auto run = [&](std::initializer_list<Step> steps) {
            PresentOrder order{};
            for (const auto& s : steps) { const auto f = order.next(s.shown, s.started); if ((f ? int64_t(*f) : -1) != s.frame) { return false; } }
            return true;
        };
        EXPECT(run({{10, 11, 10}, {11, 12, 11}, {12, 13, 12}}));
        EXPECT(run({{11, 12, 11}, {12, 12, 12}, {12, 14, 13}, {14, 15, 14}, {15, 16, 15}})); // Started late: 13 is not 12 again.
        EXPECT(run({{11, 12, 11}, {12, 13, 12}, {13, 13, 13}, {13, 15, 14}, {15, 16, 15}}));
        EXPECT(run({{11, 12, 11}, {40, 41, 40}, {41, 42, 41}}));                             // Frames left out.
        EXPECT(run({{11, 11, 11}, {11, 11, -1}, {11, 11, -1}, {11, 13, 12}}));               // The same picture again.
        // A repeat that looks like a late count is wrong once, then right again.
        PresentOrder order{};
        order.next(10, 11); order.next(11, 11); order.next(11, 12);
        for (uint32_t f = 13; f < 20; ++f) { const auto got = order.next(f, f + 1); EXPECT(f < 14 || (got && *got == f)); }
    }
    // A light's hair pass with hair in some views only: the first crash in the game was the third view having none.
    for (int hairy = 0; hairy < 16; ++hairy) {
        namespace s2 = stalker2;
        std::vector<uint8_t> views(4 * s2::VIEW_SIZE), renderer(1000), light(64);
        std::array<std::vector<uint8_t>, 4> lights{};
        const int32_t id = 2;
        s2::set_field(light.data(), s2::LIGHT_ID, id);
        s2::set_field(renderer.data(), s2::RENDERER_VIEWS, views.data());
        s2::set_field(renderer.data(), s2::RENDERER_VIEW_COUNT, int32_t(4));
        for (int i = 0; i < 4; ++i) {
            lights[i].assign(3 * s2::LIGHT_SIZE, 0xFF);
            if (i == 1) { lights[i][id * s2::LIGHT_SIZE + s2::LIGHT_FLAGS] = 0xFE; } // The light is not in this view anyway.
            s2::set_field(views.data() + i * s2::VIEW_SIZE, s2::VIEW_LIGHTS, lights[i].data());
            if ((hairy >> i & 1) == 0) { continue; }
            s2::set_field(views.data() + i * s2::VIEW_SIZE, s2::VIEW_HAIR_VALID, uint8_t(1));
            s2::set_field(views.data() + i * s2::VIEW_SIZE, s2::VIEW_HAIR_DEPTH, (void*)light.data());
        }
        const auto before = lights;
        int drawn{};
        const int hidden = s2::without_hairless_views(renderer.data(), light.data(), [&] {
            for (int i = 0; i < 4; ++i) {
                const bool draws = (lights[i][id * s2::LIGHT_SIZE + s2::LIGHT_FLAGS] & 1) != 0;
                EXPECT(draws == ((hairy >> i & 1) != 0 && i != 1));
                drawn += draws;
                EXPECT(lights[i][s2::LIGHT_FLAGS] == 0xFF); // Other lights are left alone.
            }
        });
        EXPECT(hidden + drawn == 3 && lights == before);
    }
    // Hair the first view does not see was never prepared: the second crash in the game was the third view drawing it.
    {
        namespace s2 = stalker2;
        std::vector<uint8_t> views(4 * s2::VIEW_SIZE);
        std::array<std::vector<uint8_t>, 4> elements{};
        std::array<std::array<uint8_t, 0x100>, 6> meshes{}, more{}, hairs{}, instances{};
        const std::array<uint8_t, 5> types{0, 1, 2, 1, 3}; // Instance 5 is out of range.
        for (int k = 0; k < 6; ++k) {
            s2::set_field(instances[k].data(), s2::HAIR_INSTANCE_INDEX, int32_t(k));
            s2::set_field(hairs[k].data(), 0, (void*)instances[k].data());
            // Both ways a mesh can hold its elements.
            s2::set_field(k % 2 ? more[k].data() : meshes[k].data(), s2::MESH_HAIR, (void*)hairs[k].data());
            if (k % 2) { s2::set_field(meshes[k].data(), s2::MESH_MORE_ELEMENTS, (void*)more[k].data()); }
        }
        const auto fill = [&] {
            for (int v = 0; v < 4; ++v) {
                auto* const view = views.data() + v * s2::VIEW_SIZE;
                elements[v].assign(6 * s2::HAIR_ELEMENT_SIZE, uint8_t(0xA0 + v));
                for (int k = 0; k < 6; ++k) { s2::set_field(elements[v].data() + k * s2::HAIR_ELEMENT_SIZE, 0, (void*)meshes[k].data()); }
                s2::set_field(view, s2::VIEW_HAIR_ELEMENTS, v == 1 ? nullptr : elements[v].data());
                s2::set_field(view, s2::VIEW_HAIR_ELEMENT_COUNT, int32_t(v == 1 ? 0 : 6));
            }
        };
        const auto count = [&](int v) { return s2::field<int32_t>(views.data() + v * s2::VIEW_SIZE, s2::VIEW_HAIR_ELEMENT_COUNT); };
        const s2::HairVisibility visibility{types.data(), int32_t(types.size())}, none{};
        fill();
        const auto first = elements[0];
        EXPECT(s2::remove_unprepared_hair(views.data(), 4, &visibility) == 8);
        EXPECT(count(0) == 6 && elements[0] == first && count(1) == 0 && count(2) == 2 && count(3) == 2);
        for (const int v : {2, 3}) {
            EXPECT(s2::field<void*>(elements[v].data(), 0) == meshes[1].data());
            EXPECT(s2::field<void*>(elements[v].data() + s2::HAIR_ELEMENT_SIZE, 0) == meshes[3].data());
        }
        EXPECT(s2::remove_unprepared_hair(views.data(), 4, &visibility) == 0);
        for (const auto* nothing : {&none, (const s2::HairVisibility*)nullptr}) { // No hair in the first view at all, as in the crash.
            fill();
            EXPECT(s2::remove_unprepared_hair(views.data(), 4, nothing) == 12 && count(0) == 6 && count(2) == 0 && count(3) == 0);
        }
        EXPECT(s2::remove_unprepared_hair(nullptr, 4, &visibility) == 0);
    }
    // Processor time counts work, not waiting.
    {
        CpuTimes times{};
        times.present(false, 0.25);
        std::optional<CpuTimes::Report> report{};
        for (int frame = 0; !report && frame < 200; ++frame) {
            LARGE_INTEGER start{}, now{}, frequency{};
            QueryPerformanceFrequency(&frequency);
            QueryPerformanceCounter(&start);
            do { QueryPerformanceCounter(&now); } while (double(now.QuadPart - start.QuadPart) / double(frequency.QuadPart) < 0.005);
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            report = times.present(false, 0.25);
        }
        EXPECT(report && !report->quad_views && report->interval > 14);
        const double busy = report ? report->threads[CpuTimes::PRESENT] : 0;
        std::printf("cpu times: %.1f ms between frames, %.1f ms busy\n", report ? report->interval : 0, busy);
        EXPECT(busy > 2.5 && busy < 7.5 && report->process >= busy * 0.9);
        EXPECT(!times.present(true, 0)); // Switched: start again.
        EXPECT(times.present(true, 0));
    }
    if (argc > 1) {
        std::ifstream file{argv[1], std::ios::binary};
        const std::vector<char> exe{std::istreambuf_iterator<char>{file}, {}};
        const auto u32 = [&](size_t at) { uint32_t v{}; std::memcpy(&v, exe.data() + at, 4); return v; };
        const size_t pe = u32(0x3C), sections = pe + 24 + (u32(pe + 20) & 0xFFFF);
        for (size_t s = sections; s < sections + 40 * (u32(pe + 4) >> 16); s += 40) {
            if (std::memcmp(exe.data() + s, ".text", 6) != 0) { continue; }
            const std::span code{reinterpret_cast<const uint8_t*>(exe.data()) + u32(s + 20), u32(s + 16)};
            const auto address = [&](size_t offset) { return 0x140000000ull + u32(s + 12) + offset; };
            const auto gates = stalker2::find_lumen_gates(code);
            for (const auto g : gates) { std::printf("lumen gate at %llx\n", address(g - 3)); }
            const auto lookup = stalker2::find_clipmap_lookup(code);
            std::printf("shadow lookup at %llx\n", lookup ? address(*lookup) : 0ull);
            EXPECT(gates.size() == stalker2::LUMEN_GATES && lookup);
            const auto upload = uevr::quad_views::UploadMemoryCode::find(code);
            EXPECT(upload && address(*upload) == 0x140047ab4ull);
            const auto camera = uevr::quad_views::SameCamera::find_calls(code);
            EXPECT(camera && address(camera->visible) == 0x1421DF921ull && address(camera->on_screen) == 0x1422AA3DFull);
            const auto quests = uevr::quad_views::QuestChecksPace::find(code);
            EXPECT(quests && address(*quests) == 0x142637ECCull);
            const auto spare = uevr::quad_views::SpareMemoryRule::find(code);
            EXPECT(spare && address(*spare) == 0x140D04E08ull);
            const auto rain = uevr::quad_views::RainPicturePlace::find(code);
            EXPECT(rain && address(*rain) == 0x14233B5F0ull);
            const auto sun_mask = stalker2::find_sun_mask(code);
            EXPECT(sun_mask && address(*sun_mask) == 0x140284cdfull);
            const auto depth = stalker2::find_depth_pass(code), main = stalker2::find_main_pass(code), create = stalker2::find_create_view_buffers(code);
            std::printf("depth pass at %llx, main pass at %llx, camera buffer function at %llx\n", depth ? address(*depth) : 0ull, main ? address(*main) : 0ull, create ? address(*create) : 0ull);
            EXPECT(depth && main && create && stalker2::has_draw_signatures(code));
            EXPECT(stalker2::has_hair_elements(code));
            const auto distance_field = stalker2::find_distance_field_update(code);
            std::printf("distance field update at %llx\n", distance_field ? address(*distance_field) : 0ull);
            EXPECT(distance_field && address(*distance_field) == 0x142612e00ull);
            const auto casters = stalker2::find_only(code, stalker2::SORT_SHADOW_CASTERS); EXPECT(casters && address(*casters) == 0x144C481D8ull);
            const auto sun = stalker2::find_sun_shadows(code); EXPECT(sun && address(sun->fit) == 0x1424C723Aull && address(sun->skip) == 0x1422D5796ull && address(sun->is_secondary) == 0x141FF01CCull && address(sun->primary_view) == 0x141FD341Eull && address(sun->pages) == 0x1424E95FFull && address(sun->primary_returns[2]) == 0x1402F834Cull && address(sun->secondary_returns[0]) == 0x1422D8613ull);
            const auto fog = stalker2::find_fog_light(code); EXPECT(fog && address(fog->box) == 0x142352E04ull && address(fog->blur) == 0x142408764ull && address(fog->particles) == 0x1402E3D30ull);
            const auto lists = uevr::menu_wait::find_lists(code, uintptr_t(address(0)));
            EXPECT(lists && lists->names == 0x149FCBD90ull && lists->count == 0x14A0C19E4ull && lists->chunks == 0x14A0C19D0ull);
            const auto sleep = stalker2::find_latency_sleep(code); EXPECT(sleep && address(*sleep) == 0x14255EFF2ull);
            const auto draws = stalker2::find_setup_draws(code); EXPECT(draws && address(draws->function) == 0x1420F4BD8ull && address(draws->returns_to) == 0x1420E9B28ull);
            const auto gather = stalker2::find_final_gather(code); EXPECT(gather && address(gather->gather) == 0x14024C7D4ull && address(size_t(gather->object_tracing)) == 0x149EBF51Cull);
            const auto spacing = stalker2::find_probe_spacing(code); EXPECT(spacing && address(size_t(*spacing)) == 0x149EBF77Cull);
            const auto post = stalker2::find_post_processing(code); EXPECT(post && address(post->function) == 0x1425329a5ull && address(size_t(post->halvings)) == 0x14a16fb70ull);
            const auto light_cache = stalker2::find_light_cache_update(code);
            std::printf("light cache update at %llx\n", light_cache ? address(*light_cache) : 0ull);
            EXPECT(light_cache && address(*light_cache) == 0x1404776e5ull);
            const auto materials = stalker2::find_material_query(code); EXPECT(materials && address(materials->begin) == 0x1402429AAull && address(size_t(materials->wanted)) == 0x14A168A10ull);
            const auto nanite = stalker2::find_nanite_code(code);
            EXPECT(nanite && address(nanite->one_pass) == 0x1402f1345ull && address(nanite->one_pass_return) == 0x1402a1f9aull && address(nanite->picture_size) == 0x1404b4c56ull &&
                address(nanite->picture_size_return) == 0x1402a1193ull && address(nanite->create) == 0x1402a2632ull && address(nanite->create_return) == 0x1402a15e6ull &&
                address(nanite->emit) == 0x14242134full && address(nanite->emit_return) == 0x1402a1734ull && address(nanite->build_pyramid) == 0x1402722b8ull && address(nanite->keep_texture) == 0x14241cb7cull);
            const auto shaded = nanite ? stalker2::find_material_pass(code, nanite->one_pass) : std::nullopt;
            EXPECT(shaded && address(shaded->asked_return) == 0x1402d2294ull && address(shaded->shaded_return) == 0x1402eccb7ull && address(shaded->wait_for_task) == 0x14210b45aull &&
                address(shaded->clear) == 0x142452b98ull && address(shaded->clear_return) == 0x14242155dull);
            const auto eyes = stalker2::find_two_eye_code(code);
            EXPECT(eyes && address(eyes->launch) == 0x14041c936ull && address(eyes->add_visible) == 0x144e55ea6ull && address(eyes->callback_set) == 0x14041d65cull && address(eyes->register_view) == 0x1402546b2ull && address(eyes->setup_lists) == 0x14224930eull);
            const auto light = stalker2::find_light_function(code);
            std::printf("light function pass at %llx\n", light ? address(*light) : 0ull);
            EXPECT(light && address(*light) == 0x14085b61cull);
        }
    }

    // Light probes: as close in the picture as in the sharp area, never closer than 8 pixels, and the game's own where nothing is known.
    EXPECT(stalker2::outer_probe_spacing(32, 0.334f, 1.0f) == 8 && stalker2::outer_probe_spacing(32, 0.5f, 1.0f) == 16 && stalker2::outer_probe_spacing(32, 0.667f, 1.0f) == 16);
    EXPECT(stalker2::outer_probe_spacing(32, 0.334f, 0.667f) == 16 && stalker2::outer_probe_spacing(16, 0.334f, 1.0f) == 8 && stalker2::outer_probe_spacing(64, 0.667f, 1.0f) == 32 && stalker2::outer_probe_spacing(12, 0.334f, 1.0f) == 8);
    EXPECT(stalker2::outer_probe_spacing(32, 1.0f, 1.0f) == 32 && stalker2::outer_probe_spacing(32, 0.0f, 1.0f) == 32 && stalker2::outer_probe_spacing(32, 0.334f, 0.0f) == 32);
    EXPECT(stalker2::outer_probe_spacing(8, 0.334f, 1.0f) == 8 && stalker2::outer_probe_spacing(4, 0.334f, 1.0f) == 4 && stalker2::outer_probe_spacing(0, 0.334f, 1.0f) == 0);

    // One distance field for all views: users counted right, freed once, and left alone where it must be.
    for (const int count : {1, 2, 3, 4}) {
        struct Field { void* (**methods)(void*, uint32_t); int32_t users{1}; };
        static int freed; freed = 0;
        static void* (*methods[])(void*, uint32_t){[](void* p, uint32_t) { ++freed; return p; }};
        std::array<Field, 4> fields{}; std::array<std::vector<uint8_t>, 4> views{}, states{}; std::array<const void*, 4> list{};
        std::vector<uint8_t> family(0x100);
        const auto put = [](std::vector<uint8_t>& object, size_t offset, auto value) { std::memcpy(object.data() + offset, &value, sizeof(value)); };
        for (int i = 0; i < 4; ++i) {
            fields[i].methods = methods; views[i].resize(0x3000); states[i].resize(0x2000); list[i] = views[i].data();
            put(states[i], stalker2::STATE_DISTANCE_FIELD, (void*)&fields[i]); put(views[i], stalker2::VIEW_STATE, (void*)states[i].data());
            put(views[i], stalker2::VIEW_FAMILY, (void*)family.data()); put(views[i], stalker2::VIEW_STEREO_PASS, int32_t(1 + i % 2));
        }
        put(family, stalker2::FAMILY_VIEWS, (void*)list.data()); put(family, stalker2::FAMILY_VIEW_COUNT, int32_t(count));
        const bool stereo = count == 2 || count == 4;
        for (int frame = 0; frame < 3; ++frame) {
            for (int i = 0; i < count; ++i) {
                auto* const own = stalker2::share_distance_field(views[i].data());
                EXPECT((own != nullptr) == (stereo && frame == 0 && i > 0));
                if (own != nullptr) { stalker2::release_distance_field(own); }
            }
        }
        EXPECT(fields[0].users == (stereo ? count : 1) && freed == (stereo ? count - 1 : 0));
        put(views[1], stalker2::VIEW_STEREO_PASS, int32_t(0)); put(states[1], stalker2::STATE_DISTANCE_FIELD, (void*)&fields[1]);
        EXPECT(stalker2::share_distance_field(views[1].data()) == nullptr);
    }

    // One light volume: every view but the first uses the first one's, and only the arrays of two eyes are changed.
    for (const int count : {2, 4}) {
        std::vector<uint8_t> all(size_t(count) * stalker2::VIEW_SIZE), family(0x100); std::array<const void*, 4> list{};
        const auto put = [](uint8_t* object, size_t offset, auto value) { std::memcpy(object + offset, &value, sizeof(value)); };
        for (int i = 0; i < count; ++i) {
            auto* const v = all.data() + size_t(i) * stalker2::VIEW_SIZE; list[i] = v;
            put(v, stalker2::VIEW_FAMILY, (void*)family.data()); put(v, stalker2::VIEW_STEREO_PASS, int32_t(count == 4 ? 1 + i % 2 : 1));
        }
        put(family.data(), stalker2::FAMILY_VIEWS, (void*)list.data()); put(family.data(), stalker2::FAMILY_VIEW_COUNT, int32_t(count));
        for (int i = 0; i < count; ++i) { EXPECT(stalker2::light_volume_owner(list[i]) == (i ? list[0] : nullptr)); }
        std::array<void*, 5> ambient{}, directional{}; std::vector<uint8_t> volumes(96); int marks[10]{};
        for (int i = 0; i < 5; ++i) { ambient[i] = &marks[i]; directional[i] = &marks[5 + i]; }
        EXPECT(!stalker2::two_light_volumes(all.data(), count, volumes.data()));
        put(volumes.data(), 16, (void*)ambient.data()); put(volumes.data(), 24, int32_t(4)); put(volumes.data(), 48, (void*)directional.data()); put(volumes.data(), 56, int32_t(4));
        EXPECT(stalker2::two_light_volumes(all.data(), count, volumes.data()) && !stalker2::two_light_volumes(all.data(), 1, volumes.data()) && !stalker2::two_light_volumes(nullptr, count, volumes.data()));
        stalker2::share_light_volumes(volumes.data());
        EXPECT(ambient[0] == &marks[0] && ambient[1] == &marks[1] && ambient[2] == &marks[0] && ambient[3] == &marks[1] && ambient[4] == &marks[4]);
        EXPECT(directional[2] == &marks[5] && directional[3] == &marks[6] && directional[4] == &marks[9]);
        put(volumes.data(), 56, int32_t(2)); EXPECT(!stalker2::two_light_volumes(all.data(), count, volumes.data())); put(volumes.data(), 56, int32_t(4));
        put(all.data() + stalker2::VIEW_SIZE, stalker2::VIEW_STEREO_PASS, int32_t(0)); EXPECT(!stalker2::two_light_volumes(all.data(), count, volumes.data()));
    }

    // Distant shadow casters: an inner view takes its own outer view's lists, only within a frame and only for the same shadow.
    {
        std::array<std::vector<uint8_t>, 4> views{}; std::array<const void*, 4> list{}; std::vector<uint8_t> family(0x100);
        const auto put = [](std::vector<uint8_t>& object, size_t offset, auto value) { std::memcpy(object.data() + offset, &value, sizeof(value)); };
        for (int i = 0; i < 4; ++i) {
            views[i].resize(0x3000); list[i] = views[i].data(); put(views[i], stalker2::VIEW_FAMILY, (void*)family.data());
            put(views[i], stalker2::VIEW_STEREO_PASS, int32_t(1 + i % 2)); put(views[i], stalker2::VIEW_PRIMARY_INDEX, int32_t(i / 2 * 2));
        }
        put(family, stalker2::FAMILY_VIEWS, (void*)list.data()); put(family, stalker2::FAMILY_VIEW_COUNT, int32_t(4));
        int graph{}, light{}, planes{}; std::array<double, 16> matrix[2]{}; matrix[0].fill(1.5); matrix[1].fill(2.5); std::array<double, 3> origin{}; std::array<float, 4> sphere{};
        std::array<std::array<uint8_t, 40>, 4> lists{}; std::array<std::array<uint8_t, 112>, 4> tiles{};
        const auto sort = [&](int view, int kind) { return stalker2::CasterSort{&graph, views[view].data(), &light, kind, &matrix[view / 2], 5, &planes, &origin, &sphere, 100.0f, true, false, nullptr, lists[view].data(), tiles[view].data(), nullptr}; };
        stalker2::ShadowCasters casters{};
        for (int frame = 0; frame < 3; ++frame) {
            casters.begin_frame();
            for (int v = 0; v < 4; ++v) { lists[v].fill(uint8_t(10 * frame + v)); tiles[v].fill(uint8_t(100 + 10 * frame + v)); }
            EXPECT(!casters.reuse(sort(1, 0), false));
            for (const int v : {0, 2}) { EXPECT(!casters.reuse(sort(v, 0), false)); casters.keep(sort(v, 0), false); }
            for (const int v : {1, 3}) {
                const auto same = sort(v, 0); auto other = same; EXPECT(!casters.reuse(sort(v, 1), false));
                other.planes = 6; EXPECT(!casters.reuse(other, false)); other = same; other.to_shadow = &matrix[1 - v / 2]; EXPECT(!casters.reuse(other, false)); other = same; other.graph = nullptr; EXPECT(!casters.reuse(other, false));
                EXPECT(lists[v][0] == 10 * frame + v && casters.reuse(same, false));
                EXPECT(lists[v][31] == 10 * frame + v - 1 && lists[v][32] == 10 * frame + v && tiles[v][103] == 100 + 10 * frame + v - 1 && tiles[v][104] == 100 + 10 * frame + v); // Not a byte more.
            }
        }
        for (int i = 0; i < 100; ++i) { casters.keep(sort(0, i), false); } // More than fit: the rest is sorted by the engine.
        EXPECT(casters.reuse(sort(1, 0), false) && !casters.reuse(sort(1, 90), false));
        put(family, stalker2::FAMILY_VIEW_COUNT, int32_t(2)); put(views[1], stalker2::VIEW_PLACE, 6.4); casters.begin_frame(); casters.keep(sort(0, 0), false); EXPECT(!casters.reuse(sort(1, 0), false));
        // One set of shadows for both eyes: every view takes the first one's, with two views and with four.
        for (const int count : {2, 4}) {
            put(family, stalker2::FAMILY_VIEW_COUNT, int32_t(count)); casters.begin_frame();
            for (int v = 0; v < 4; ++v) { put(views[v], stalker2::VIEW_STEREO_PASS, int32_t(count == 2 ? 1 : 1 + v % 2)); lists[v].fill(uint8_t(v)); }
            for (int v = 0; v < count; ++v) {
                auto one = sort(v, 0); one.to_shadow = &matrix[0]; EXPECT(casters.reuse(one, true) == (v > 0)); EXPECT(lists[v][0] == 0);
                if (v == 0) { casters.keep(one, true); } else { one.to_shadow = &matrix[1]; EXPECT(!casters.reuse(one, true)); }
                EXPECT(stalker2::first_view_of(views[v].data()) == (v > 0 ? views[0].data() : nullptr));
            }
            put(views[1], stalker2::VIEW_STEREO_PASS, int32_t(0)); EXPECT(stalker2::first_view_of(views[1].data()) == nullptr);
        }
    }

    // Light caches: an inner view takes both blocks of its own outer view, once, and only from the same place and graph.
    {
        std::array<std::vector<uint8_t>, 4> views{}, states{}; std::array<const void*, 4> list{}; std::vector<uint8_t> family(0x100);
        const auto put = [](std::vector<uint8_t>& object, size_t offset, auto value) { std::memcpy(object.data() + offset, &value, sizeof(value)); };
        for (int i = 0; i < 4; ++i) {
            views[i].resize(0x3000); states[i].resize(0x2000); list[i] = views[i].data();
            put(views[i], stalker2::VIEW_STATE, (void*)states[i].data()); put(views[i], stalker2::VIEW_FAMILY, (void*)family.data());
            put(views[i], stalker2::VIEW_STEREO_PASS, int32_t(1 + i % 2)); put(views[i], stalker2::VIEW_PRIMARY_INDEX, int32_t(i / 2 * 2));
            put(views[i], stalker2::VIEW_LOCATION, double(i / 2 * 6.4));
        }
        put(family, stalker2::FAMILY_VIEWS, (void*)list.data()); put(family, stalker2::FAMILY_VIEW_COUNT, int32_t(4));
        struct Update { std::vector<uint8_t> in = std::vector<uint8_t>(0x300), out = std::vector<uint8_t>(0x60); std::array<std::vector<uint8_t>, 2> blocks{}; };
        const auto update = [&](int view, uint8_t mark, bool heap) {
            static std::vector<uint8_t> more_in(0x280), more_out(0x40);
            Update u{};
            auto& in = heap ? more_in : u.in; auto& out = heap ? more_out : u.out;
            for (int c = 0; c < 2; ++c) {
                u.blocks[c].assign(stalker2::CACHE_BLOCK_SIZE + 8, uint8_t(mark + c));
                put(in, c * stalker2::CACHE_INPUT_SIZE + stalker2::CACHE_INPUT_VIEW, (void*)views[view].data());
                put(out, c * 0x10, (void*)(states[view].data() + 0x100 * (c + 1))); put(out, c * 0x10 + 8, (void*)u.blocks[c].data());
            }
            if (heap) { put(u.in, stalker2::CACHE_INPUTS_HEAP, (void*)in.data()); put(u.out, stalker2::CACHE_OUTPUTS_HEAP, (void*)out.data()); }
            put(u.in, stalker2::CACHE_INPUTS_NUM, int32_t(2)); put(u.out, stalker2::CACHE_OUTPUTS_NUM, int32_t(2));
            return u;
        };
        int graph{}, other{};
        stalker2::LightCaches caches{};
        for (int frame = 0; frame < 3; ++frame) {
            for (int eye = 0; eye < 2; ++eye) {
                auto outer = update(eye * 2, uint8_t(10 + frame * 40 + eye * 10), frame == 1);
                EXPECT(!caches.reuse(&graph, outer.in.data(), outer.out.data())); caches.keep(&graph, outer.in.data(), outer.out.data());
                auto inner = update(eye * 2 + 1, 200, frame == 2);
                EXPECT(!caches.reuse(&other, inner.in.data(), inner.out.data()) && inner.blocks[0][0] == 200);
                EXPECT(caches.reuse(&graph, inner.in.data(), inner.out.data()));
                for (int c = 0; c < 2; ++c) {
                    EXPECT(std::memcmp(inner.blocks[c].data(), outer.blocks[c].data(), stalker2::CACHE_BLOCK_SIZE) == 0);
                    EXPECT(inner.blocks[c][stalker2::CACHE_BLOCK_SIZE] == 200 + c); // Not a byte more.
                }
                EXPECT(!caches.reuse(&graph, inner.in.data(), inner.out.data()));
            }
        }
        auto outer = update(0, 5, false); caches.keep(&graph, outer.in.data(), outer.out.data());
        put(views[1], stalker2::VIEW_LOCATION, 1.0);
        auto moved = update(1, 200, false); EXPECT(!caches.reuse(&graph, moved.in.data(), moved.out.data()) && moved.blocks[0][0] == 200);
        put(views[1], stalker2::VIEW_LOCATION, 0.0); put(family, stalker2::FAMILY_VIEW_COUNT, int32_t(2));
        put(views[1], stalker2::VIEW_LOCATION, 6.4); auto two = update(1, 200, false); EXPECT(!caches.reuse(&graph, two.in.data(), two.out.data()));
    }

    // One Nanite pass: only for proper stereo views, the kept pyramid only for the picture right after, every view gets the result.
    for (const int count : {1, 2, 3, 4}) {
        using Rect = stalker2::NaniteMerge::Rect;
        std::vector<uint8_t> views(count * stalker2::VIEW_SIZE), family(0x100); std::vector<const void*> list{}; std::array<int, 4> states{};
        const auto put = [](std::vector<uint8_t>& object, size_t offset, auto value) { std::memcpy(object.data() + offset, &value, sizeof(value)); };
        const auto rect = [&](int i, int shift = 0) { return Rect{i * 100 + shift, 0, i * 100 + 90 + shift, i % 2 ? 80 : 120}; };
        for (int i = 0; i < count; ++i) {
            const auto v = i * stalker2::VIEW_SIZE; list.push_back(views.data() + v);
            put(views, v + stalker2::VIEW_FAMILY, (void*)family.data()); put(views, v + stalker2::VIEW_STEREO_PASS, int32_t(1 + i % 2)); put(views, v + stalker2::VIEW_STATE, (void*)&states[i]);
            put(views, v + stalker2::VIEW_RECT, rect(i)); put(views, v + stalker2::VIEW_OLD_RECT, rect(i));
        }
        put(family, stalker2::FAMILY_VIEWS, (void*)list.data()); put(family, stalker2::FAMILY_VIEW_COUNT, int32_t(count));
        struct Texture { uint32_t (**methods)(void*); int users{1}; };
        static uint32_t (*methods[])(void*){nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, [](void* t) { return uint32_t(++static_cast<Texture*>(t)->users); }, [](void* t) { return uint32_t(--static_cast<Texture*>(t)->users); }};
        Texture a{methods}, b{methods}; void* own{&states}; void* none{};
        stalker2::NaniteMerge merge{};
        const bool good = count >= 2; // Three: the frame warp's, with both sharp areas.
        EXPECT(merge.begin(views.data()) == good && merge.active() == good);
        if (!good) { continue; }
        EXPECT(merge.pyramid(&own) == &own);                 // Nothing kept yet.
        EXPECT(merge.picture_width(135) == (135 * (count * 100 - 10) + 89) / 90); // The ratio stays 1.5.
        merge.keep(&a); EXPECT(a.users == 2);
        std::vector<uint8_t> results(count * stalker2::RASTER_RESULT_SIZE + 1, 9);
        std::memset(results.data(), 7, stalker2::RASTER_RESULT_SIZE); int emitted{};
        merge.finish(results.data(), [&](const void* v, void* r) {
            EXPECT(v == list[emitted] && r == results.data() + emitted * stalker2::RASTER_RESULT_SIZE); ++emitted;
            EXPECT(static_cast<uint8_t*>(r)[119] == 7); static_cast<uint8_t*>(r)[96] = 50;
        });
        EXPECT(emitted == count && !merge.active() && results[stalker2::RASTER_RESULT_SIZE + 120] == 9 && results.back() == 9);
        EXPECT(merge.begin(views.data()) && *merge.pyramid(&own) == &a && merge.pyramid(&none) == &none);
        merge.keep(&b); EXPECT(a.users == 1 && b.users == 2);
        put(views, stalker2::VIEW_SIZE + stalker2::VIEW_OLD_RECT, rect(1, 5)); // Drawn elsewhere last time.
        EXPECT(merge.begin(views.data()) && merge.pyramid(&own) == &own);
        put(views, stalker2::VIEW_SIZE + stalker2::VIEW_OLD_RECT, rect(1)); put(views, stalker2::VIEW_SIZE + stalker2::VIEW_FLAGS, stalker2::VIEW_FLAG_NOTHING_VISIBLE);
        EXPECT(!merge.begin(views.data()) && !merge.active());
        merge.keep(nullptr); EXPECT(b.users == 1);
    }

    // Only the depth and main lists are emptied, and the view gets its own counts back.
    {
        std::vector<int32_t> commands(1976 / 4), own(12000 / 4);
        for (size_t i = 0; i < commands.size(); ++i) { commands[i] = int32_t(i) + 1; }
        for (size_t i = 0; i < own.size(); ++i) { own[i] = int32_t(i) + 1; }
        const auto view_before = own; auto expected = commands;
        for (const size_t pass : {0, 2}) { for (const size_t at : {pass * 16 + 8, 608 + pass * 4, 760 + pass * 16 + 8, 1368 + pass * 16 + 8}) { expected[at / 4] = 0; } }
        const auto counts = stalker2::empty_shared_lists(own.data(), commands.data());
        EXPECT(commands == expected && own[11208 / 4] == 0 && own[11212 / 4] == view_before[11212 / 4] && own[11216 / 4] == 0);
        stalker2::restore_dynamic_counts(own.data(), counts); EXPECT(own == view_before);
    }
    // The left list receives every object once.
    {
        stalker2::SeenObjects seen{}; std::vector<int32_t> got{};
        for (int frame = 0; frame < 2; ++frame) {
            seen.reset(); got.clear(); EXPECT(seen.calls() == 0);
            for (auto part : std::vector<std::vector<int32_t>>{{5, 70000, 3}, {3, 9, 5}, {}, {9, 70000}, {200001}}) {
                stalker2::ObjectList list{part.data(), int32_t(part.size()), int32_t(part.size())}; seen.filter(list);
                got.insert(got.end(), list.data, list.data + list.num);
            }
            EXPECT((got == std::vector<int32_t>{5, 70000, 3, 9, 200001}) && seen.calls() == 5 && seen.kept() == 5 && seen.dropped() == 4);
        }
    }
    // The wide culling view holds every point either eye sees, near and far, for parallel, canted and rolled eyes, and is not
    // much wider than both.
    {
        using M = std::array<std::array<double, 4>, 4>;
        const auto mul = [](const M& a, const M& b) { M o{}; for (int r = 0; r < 4; ++r) for (int c = 0; c < 4; ++c) for (int k = 0; k < 4; ++k) o[r][c] += a[r][k] * b[k][c]; return o; };
        const auto turn = [&](double yaw, double pitch, double roll) {
            const double y[2]{std::cos(yaw), std::sin(yaw)}, p[2]{std::cos(pitch), std::sin(pitch)}, q[2]{std::cos(roll), std::sin(roll)};
            return mul(mul(M{{{y[0], 0, y[1], 0}, {0, 1, 0, 0}, {-y[1], 0, y[0], 0}, {0, 0, 0, 1}}}, M{{{1, 0, 0, 0}, {0, p[0], p[1], 0}, {0, -p[1], p[0], 0}, {0, 0, 0, 1}}}), M{{{q[0], q[1], 0, 0}, {-q[1], q[0], 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}}); };
        const auto lens = [](double l, double r, double d, double u) { M o{}; o[0][0] = 2 / (r - l); o[1][1] = 2 / (u - d); o[2][0] = -(r + l) / (r - l); o[2][1] = -(u + d) / (u - d); o[2][3] = 1; o[3][2] = 10; return o; };
        const auto put = [](std::vector<uint8_t>& o, size_t at, const M& m) { for (int i = 0; i < 16; ++i) { const float f = float(m[i / 4][i % 4]); std::memcpy(o.data() + at + i * 4, &f, 4); } };
        for (const double cant : {0.0, 0.09, 0.17}) for (const double yaw : {0.0, 1.3, -2.7}) for (const double pitch : {0.0, -0.8}) for (const double roll : {0.0, 0.5}) {
            const M head = turn(yaw, pitch, roll); M see[2]{mul(head, turn(cant, 0, 0)), mul(head, turn(-cant, 0, 0))}, eye_lens[2]{lens(-1.4, 0.9, -1.2, 1.1), lens(-0.9, 1.4, -1.2, 1.1)};
            std::array<double, 3> origin[2]{{250000.0, -91000.0, 4000.0}, {}};
            for (int i = 0; i < 3; ++i) { origin[1][i] = origin[0][i] + 6.5 * head[i][0]; }
            std::vector<uint8_t> cull[2]{std::vector<uint8_t>(944), std::vector<uint8_t>(944)}, view[2]{std::vector<uint8_t>(4000), std::vector<uint8_t>(4000)};
            for (int e = 0; e < 2; ++e) {
                put(cull[e], stalker2::CULL_TO_VIEW, see[e]); put(cull[e], stalker2::CULL_PROJECTION, eye_lens[e]); put(cull[e], stalker2::CULL_TO_CLIP, mul(see[e], eye_lens[e]));
                std::array<double, 3> back{-origin[e][0], -origin[e][1], -origin[e][2]};
                std::memcpy(view[e].data() + stalker2::VIEW_ORIGIN, &origin[e], 24); std::memcpy(view[e].data() + stalker2::VIEW_TRANSLATION, &back, 24);
            }
            // The view the sun's shadows are fitted to: the engine's own arithmetic on it gives a volume that holds both eyes.
            for (int e = 0; e < 2; ++e) {
                view[e].resize(8000);
                std::memcpy(view[e].data() + stalker2::SUN_TO_VIEW, &see[e], 128); std::memcpy(view[e].data() + stalker2::SUN_LENS, &eye_lens[e], 128);
            }
            {
                stalker2::SunView sun{}; const auto left_before = view[0]; EXPECT(sun.make(view[0].data(), view[1].data()) && view[0] == left_before);
                const auto l = stalker2::field<M>(sun.view.data(), stalker2::SUN_LENS), s = stalker2::field<M>(sun.view.data(), stalker2::SUN_TO_VIEW);
                EXPECT(s == see[0] && sun.back > 0 && sun.back < 60 && l[2][3] == 1 && l[3][3] == 0);
                bool inside = true;
                for (int e = 0; e < 2; ++e) for (const double z : {10.0, 300.0, 50000.0}) for (const int x : {-1, 1}) for (const int y : {-1, 1}) {
                    const double at[3]{(x - eye_lens[e][2][0]) / eye_lens[e][0][0] * z, (y - eye_lens[e][2][1]) / eye_lens[e][1][1] * z, z}; double p[3]{}, q[3]{};
                    for (int r = 0; r < 3; ++r) { for (int k = 0; k < 3; ++k) { p[r] += at[k] * see[e][r][k]; } p[r] += origin[e][r] - sun.origin[r]; }
                    for (int k = 0; k < 3; ++k) for (int r = 0; r < 3; ++r) { q[k] += p[r] * see[0][r][k]; }
                    for (int axis = 0; axis < 2; ++axis) { const double far_side = 1 / l[axis][axis]; inside &= q[axis] >= -q[2] * far_side * (1 + l[2][axis]) && q[axis] <= q[2] * far_side * (1 - l[2][axis]); }
                    if (e == 0) { inside &= std::fabs(q[2] - z - sun.back) < 0.01; } // Distances stay the left eye's.
                }
                EXPECT(inside);
                auto odd = view[1]; double zero{}; std::memcpy(odd.data() + stalker2::SUN_LENS, &zero, 8); EXPECT(!sun.make(view[0].data(), odd.data()));
                odd = view[1]; std::array<double, 3> away{1, 2, 3}; std::memcpy(odd.data() + stalker2::VIEW_ORIGIN, &away, 24); EXPECT(!sun.make(view[0].data(), odd.data()));
            }
            // What an inner view misses: never a box with a point in view, and nearly every one that is far off to the side.
            {
                stalker2::ViewCone cone{}; EXPECT(cone.make(view[0].data()));
                std::mt19937 dice{7}; std::uniform_real_distribution<double> any{-1, 1}; int wrongly{}, missed{}, clear{}, clear_missed{};
                for (int i = 0; i < 3000; ++i) {
                    const double reach = std::pow(10.0, 2 + 1.5 * (any(dice) + 1)); std::array<double, 3> middle{}, half{};
                    for (int k = 0; k < 3; ++k) { middle[k] = origin[0][k] + any(dice) * reach; half[k] = std::fabs(any(dice)) * reach * 0.2; }
                    const auto slopes = [&](double x, double y, double z, double (&q)[3]) {
                        const double p[3]{middle[0] + x * half[0] - origin[0][0], middle[1] + y * half[1] - origin[0][1], middle[2] + z * half[2] - origin[0][2]};
                        for (int c = 0; c < 3; ++c) { q[c] = 0; for (int r = 0; r < 3; ++r) { q[c] += p[r] * see[0][r][c]; } }
                    };
                    bool in_view = false; double q[3];
                    for (int n = 0; n < 60; ++n) {
                        slopes(any(dice), any(dice), any(dice), q);
                        in_view |= q[2] > 0 && std::fabs(q[0] * eye_lens[0][0][0] + q[2] * eye_lens[0][2][0]) <= q[2] && std::fabs(q[1] * eye_lens[0][1][1] + q[2] * eye_lens[0][2][1]) <= q[2];
                    }
                    const bool misses = cone.misses(middle, half); missed += misses; wrongly += misses && in_view;
                    slopes(0, 0, 0, q); const double size = std::hypot(half[0], half[1], half[2]) + 25;
                    if (q[2] < -size || std::fabs(q[0]) > 1.5 * std::fabs(q[2]) + 2 * size) { ++clear; clear_missed += misses; }
                }
                EXPECT(wrongly == 0 && missed > 1000 && clear > 500 && clear_missed == clear);
                auto odd = view[0]; const double zero{}; std::memcpy(odd.data() + stalker2::SUN_LENS, &zero, 8); EXPECT(!cone.make(odd.data()));
            }
            const auto before = cull[0], right_before = cull[1];
            EXPECT(stalker2::cover_both_eyes(cull[0].data(), cull[1].data(), view[0].data(), view[1].data()) && cull[1] == right_before);
            EXPECT(std::memcmp(cull[0].data(), before.data(), stalker2::CULL_TO_CLIP) == 0 && std::memcmp(cull[0].data() + stalker2::CULL_TO_CLIP + 64, before.data() + stalker2::CULL_TO_CLIP + 64, 944 - stalker2::CULL_TO_CLIP - 64) == 0);
            float wide[4][4]; std::memcpy(wide, cull[0].data() + stalker2::CULL_TO_CLIP, 64);
            bool inside = true; double least = 1;
            for (int e = 0; e < 2; ++e) for (const double z : {10.0, 11.0, 40.0, 300.0, 50000.0}) for (int x = -4; x <= 4; ++x) for (int y = -4; y <= 4; ++y) {
                const double at[3]{(x / 4.0 - eye_lens[e][2][0]) / eye_lens[e][0][0] * z, (y / 4.0 - eye_lens[e][2][1]) / eye_lens[e][1][1] * z, z};
                double p[4]{0, 0, 0, 1}, c[4]{};
                for (int r = 0; r < 3; ++r) { for (int k = 0; k < 3; ++k) { p[r] += at[k] * see[e][r][k]; } p[r] += origin[e][r] - origin[0][r]; }
                for (int k = 0; k < 4; ++k) for (int r = 0; r < 4; ++r) { c[k] += p[r] * wide[r][k]; }
                inside &= std::fabs(c[0]) <= c[3] && std::fabs(c[1]) <= c[3] && c[2] <= c[3] && c[2] > 0;
                if (z == 50000.0) { least = std::min(least, 1 - std::fabs(c[0]) / c[3]); }
            }
            EXPECT(inside && least < 0.03);
            std::vector<uint8_t> bad = before; bad[stalker2::CULL_TO_CLIP + 2] ^= 0x80; const auto kept = bad;
            EXPECT(!stalker2::cover_both_eyes(bad.data(), cull[1].data(), view[0].data(), view[1].data()) && bad == kept);
        }
    }

    // Marking the draws no inner view can see: the engine's merging, done here again, must give the same draws.
    {
        namespace s2 = stalker2;
        std::vector<uint8_t> view(8000); const s2::Matrix64 straight{{{1, 0, 0, 0}, {0, 1, 0, 0}, {0, 0, 1, 0}, {0, 0, 0, 1}}}, lens{{{2, 0, 0, 0}, {0, 2, 0, 0}, {0, 0, 0, 1}, {0, 0, 10, 0}}};
        std::memcpy(view.data() + s2::SUN_TO_VIEW, &straight, 128); std::memcpy(view.data() + s2::SUN_LENS, &lens, 128);
        std::array<s2::ViewCone, 2> cones{}; EXPECT(cones[0].make(view.data()));
        const double beside = 100; std::memcpy(view.data() + s2::VIEW_ORIGIN, &beside, 8); EXPECT(cones[1].make(view.data()));
        // Objects: 0 ahead, 1 far left, 2 behind, 3 with a broken size, 4 seen by the second view only.
        std::vector<uint8_t> bounds(5 * s2::BOUNDS_SIZE), first_block(s2::BOUNDS_PER_BLOCK * s2::BOUNDS_SIZE); const uint8_t *const second = bounds.data(), *const first = first_block.data(); const void* const blocks[]{&first, &second, nullptr};
        const auto object = [&](size_t i, std::array<double, 3> middle, double half, double radius) { const std::array<double, 3> h{half, half, half}; auto* const p = bounds.data() + i * s2::BOUNDS_SIZE; std::memcpy(p, &middle, 24); std::memcpy(p + 24, &h, 24); std::memcpy(p + 48, &radius, 8); };
        object(0, {0, 0, 1000}, 10, 18); object(1, {-5000, 0, 1000}, 10, 18); object(2, {0, 0, -1000}, 10, 18); object(3, {-5000, 0, 1000}, 1e7, 18); object(4, {600, 0, 1000}, 10, 18);
        struct In { int32_t object, bucket; uint8_t kind; bool dynamic, buffer; uint32_t instances; };
        const std::vector<In> in{{1, 7, 0, false, false, 1}, {2, 7, 0, false, false, 1}, // One draw, unseen.
            {1, 8, 0, false, true, 1}, {0, 8, 0, false, true, 1},                       // One draw, half seen.
            {1, 8, 1, false, true, 1},                                                  // Same bucket, another kind: a draw of its own, unseen.
            {1, -1, 0, false, false, 1}, {2, -1, 0, false, true, 1},                    // Never merged.
            {1, 9, 0, true, false, 1}, {77, 9, 1, false, false, 1}, {3, 5, 0, false, false, 1}, {4, 5, 1, false, false, 1}, {1, 4, 0, false, false, 400}};
        const std::vector<bool> marks{true, false, true, true, true, false, false, false, false, false};
        for (const bool merge : {true, false}) {
            std::vector<uint8_t> pass(2000), commands(in.size() * s2::COMMAND_SIZE), draws(in.size() * s2::DRAW_SIZE); std::vector<uint32_t> plain{};
            s2::List list{commands.data(), int32_t(in.size()), int32_t(in.size())}, places{(uint8_t*)blocks, 3, 3}; const s2::List* const places_at = &places;
            for (size_t i = 0; i < in.size(); ++i) {
                auto* const c = commands.data() + i * s2::COMMAND_SIZE; const int32_t instances = in[i].dynamic ? int32_t(0x80000005) : 5;
                const int32_t in_scene = in[i].object == 77 ? 2050 : in[i].object + 1024; std::memcpy(c + s2::COMMAND_OBJECT, &in_scene, 4); std::memcpy(c + s2::COMMAND_INSTANCES, &instances, 4); std::memcpy(c + s2::COMMAND_BUCKET, &in[i].bucket, 4); c[s2::COMMAND_CULLING] = uint8_t(in[i].kind | 0xA8);
                const bool same = merge && i > 0 && in[i].bucket != -1 && in[i].bucket == in[i - 1].bucket && in[i].kind == in[i - 1].kind;
                if (!same) { plain.push_back(in[i].buffer ? uint32_t(plain.size()) * 40 | 1 : in[i].instances * 2); } else if ((plain.back() & 1) == 0) { plain.back() += 2; }
            }
            std::memcpy(pass.data() + s2::PASS_BOUNDS, &places_at, 8);
            const auto count = int32_t(plain.size()); uint8_t* const draws_at = draws.data();
            std::memcpy(pass.data() + s2::PASS_CULLING + s2::CULLING_DRAWS, &draws_at, 8); std::memcpy(pass.data() + s2::PASS_CULLING + s2::CULLING_DRAW_COUNT, &count, 4);
            for (int32_t i = 0; i < count; ++i) { std::memcpy(draws.data() + i * s2::DRAW_SIZE, &plain[i], 4); }
            s2::InnerSkip skip{}; EXPECT(skip.read(pass.data(), list, merge, cones));
            const auto untouched = draws; list.num = count - 1; EXPECT(!skip.mark(pass.data(), list) && draws == untouched); // Merged unlike this: hands off.
            list.num = count; EXPECT(skip.mark(pass.data(), list) && skip.counts().objects == in.size() && skip.counts().refused == 1);
            uint32_t marked{};
            for (int32_t i = 0; i < count; ++i) {
                const auto value = s2::field<uint32_t>(draws.data(), size_t(i) * s2::DRAW_SIZE); uint32_t number = value >> 1; uint64_t offset = number;
                const bool mark = (value & 1) != 0 ? draw_mark::take_off_offset(offset) : draw_mark::take_off_count(number);
                EXPECT((value & 1) == (plain[i] & 1) && ((value & 1) != 0 ? uint32_t(offset) : number) == plain[i] >> 1); // Without the mark it is as it was.
                if (merge) { EXPECT(mark == marks[i]); }
                marked += mark;
            }
            EXPECT(marked == skip.counts().marked && (merge ? marked == 4 : marked == 6));
            pass[s2::PASS_CULLING + s2::CULLING_ONE_BUFFER] = 1; EXPECT(!skip.read(pass.data(), list, merge, cones));
        }
        for (uint32_t n : {0u, 1u, 255u, draw_mark::COUNT, draw_mark::COUNT + 256, 100000u}) { auto same = n; EXPECT(!draw_mark::take_off_count(same) && same == n); }
    }

    { // Waiting for the main menu: a small copy of the game's lists, with holes in it.
        namespace mw = uevr::menu_wait;
        std::map<uintptr_t, std::vector<uint8_t>> memory{};
        const auto put = [&](uintptr_t at, const auto& value) { std::vector<uint8_t> b(sizeof(value)); std::memcpy(b.data(), &value, sizeof(value)); memory[at] = b; };
        const auto read = [&](uintptr_t at, void* to, size_t size) {
            for (size_t k = 0; k < size; ++k) {
                auto it = memory.upper_bound(at + k); if (it == memory.begin()) { return false; } --it;
                if (at + k - it->first >= it->second.size()) { return false; }
                static_cast<uint8_t*>(to)[k] = it->second[at + k - it->first];
            }
            return true;
        };
        constexpr uintptr_t NAMES = 0x1000, COUNT = 0x2000, CHUNKS = 0x2010, LIST = 0x3000, CHUNK = 0x100000, TEXT = 0x1000000, TYPES = 0x2000000, THINGS = 0x3000000;
        const mw::Lists lists{NAMES, COUNT, CHUNKS};
        uint32_t next_name{}; std::map<std::string, uint32_t> ids{};
        const auto name = [&](const std::string& t) { if (const auto f = ids.find(t); f != ids.end()) { return f->second; } const auto id = next_name; std::vector<uint8_t> b(2 + t.size()); const auto head = uint16_t(t.size() << 6); std::memcpy(b.data(), &head, 2); std::memcpy(b.data() + 2, t.data(), t.size()); memory[TEXT + id * 2] = b; next_name += uint32_t(b.size() + 1) / 2 + 1; return ids[t] = id; };
        uint32_t objects{}; std::map<std::string, uintptr_t> types{};
        const auto add = [&](const std::string& type, const std::string& own) {
            if (!types.contains(type)) { const auto at = TYPES + types.size() * 0x100; put(at + 0x18, name(type)); types[type] = at; }
            const auto at = THINGS + objects * 0x100; struct { uintptr_t t; uint32_t n, k; } head{types[type], name(own), 0}; put(at + 0x10, head);
            put(CHUNK + (objects / 65536) * 0x200000 + (objects % 65536) * 24, at); put(COUNT, int32_t(++objects));
        };
        EXPECT(!mw::look(lists, read).readable); put(NAMES, TEXT); put(CHUNKS, LIST); put(LIST, CHUNK); put(LIST + 8, CHUNK + 0x200000);
        for (int i = 0; i < 150; ++i) { add("Class" + std::to_string(i), "Thing"); if (i == 50) { EXPECT(!mw::look(lists, read).readable); } }
        auto seen = mw::look(lists, read); EXPECT(seen.readable && !seen.menu && !seen.level);
        add("World", "MainMenuMap"); add("W_StartMenuMainView_C", "Default__W_StartMenuMainView_C"); add("W_IdleScreenView_C", "W_IdleScreenView_C"); objects += 7; put(COUNT, int32_t(objects)); // Empty places.
        seen = mw::look(lists, read); EXPECT(seen.readable && !seen.menu && seen.level && seen.menu_level && !mw::reason(seen, 0, 5000, true)); // Shaders may take as long as they like.
        objects = 65536 + 3; add("W_StartMenuMainView_C", "W_StartMenuMainView_C"); seen = mw::look(lists, read); EXPECT(seen.menu); // In the second chunk.
        EXPECT(!mw::reason(seen, 0.4, 50, true) && mw::reason(seen, 2.1, 50, true)); memory.erase(LIST); seen = mw::look(lists, read); EXPECT(seen.menu); memory.erase(CHUNKS); EXPECT(!mw::look(lists, read).readable);
        EXPECT(!mw::reason({}, 0, 100, false) && mw::reason({}, 0, 106, false) && !mw::reason({}, 0, 5000, true)); // Not recognised at all: the fixed time. Only for a moment: go on looking.
        mw::Seen game{true, false, false, true}; EXPECT(!mw::reason(game, 0, 60, true) && mw::reason(game, 0, 181, true)); game.menu_level = true; EXPECT(!mw::reason(game, 0, 5000, true));
    }
    { // Frame lock: the render thread runs up to two frames ahead and some frames cannot be tagged.
        namespace fl = uevr::frame_lock;
        const auto run = [](bool locked, int untagged_in_10, unsigned seed) {
            std::mt19937 random{seed}; fl::Queue queue; uint32_t number{}, drawn = 100; bool has{}; int wrong{}; std::deque<std::pair<uint32_t, bool>> pictures;
            for (int i = 0; i < 20000; ++i) {
                if (pictures.empty() || (pictures.size() < 3 && random() % 2)) {
                    const bool tagged = int(random() % 10) >= untagged_in_10; pictures.push_back({++drawn, tagged});
                    if (!tagged) { if (locked) { queue.recorded(drawn); } else { number = drawn; has = true; } }
                } else {
                    const auto [frame, tagged] = pictures.front(); pictures.pop_front();
                    if (tagged) { if (locked) { queue.shown(frame); } number = frame; has = true; }
                    if (locked && !has) { if (const auto next = queue.take()) { number = *next; has = true; } }
                    wrong += !has || number != frame; has = false;
                }
            }
            return wrong;
        };
        for (unsigned seed = 1; seed <= 20; ++seed) { for (int u = 0; u <= 10; ++u) { EXPECT(run(true, u, seed) == 0); } }
        EXPECT(run(false, 0, 1) == 0 && run(false, 3, 1) > 1000); // The old way: right only while every frame can be tagged.
        fl::Queue q; q.recorded(5); q.recorded(5); q.recorded(6); EXPECT(*q.take() == 5 && *q.take() == 6 && !q.take());
        for (uint32_t i = 10; i < 20; ++i) { q.recorded(i); }
        EXPECT(*q.take() == 17); q.recorded(3); EXPECT(*q.take() == 3 && !q.take()); // Never shown ones are dropped; a new count starts over.
        q.recorded(8); q.recorded(9); q.shown(8); EXPECT(*q.take() == 9);
        EXPECT(fl::display_time(1000000, 11, 40, 40) == 1000000 && fl::display_time(1000000, 11, 40, 42) == 1000022 && !fl::display_time(1000000, 11, 40, 39) && !fl::display_time(1000000, 11, 40, 45));
        EXPECT(!fl::display_time(0, 11, 40, 41) && !fl::display_time(1000000, 0, 40, 41) && !fl::display_time(1000000, 11, 0, 1) && fl::display_time(1000000, 11, 0xffffffffu, 1) == 1000022);
        // The headset answers for one frame while later ones are located in between: always one step a frame, whatever the order.
        std::mt19937 random{7}; int64_t last{}; uint32_t waited = 50, located = 50;
        for (int i = 0; i < 5000; ++i) {
            if (located - waited < 3 && random() % 2) { ++located; const auto t = *fl::display_time(1000000 + int64_t(waited) * 11, 11, waited, located); EXPECT(!last || t == last + 11); last = t; }
            else if (waited < located) { ++waited; }
        }
    }

    { // The gaze of an OpenXR runtime: a rotation in the head's space, seen from each eye.
        struct Q { float x, y, z, w; };
        const auto turn = [](float yaw, float pitch) { // Left and up, in degrees: yaw, then pitch.
            const float y = yaw * 0.0087266463f, p = pitch * 0.0087266463f;
            return Q{std::cos(y) * std::sin(p), std::sin(y) * std::cos(p), -std::sin(y) * std::sin(p), std::cos(y) * std::cos(p)};
        };
        const auto is = [](const std::optional<Point>& p, float x, float y) { return p && std::fabs(p->x - x) < 0.001f && std::fabs(p->y - y) < 0.001f; };
        const Q ahead{0, 0, 0, 1};
        EXPECT(is(direction_tangents(ahead, ahead), 0, 0));
        EXPECT(is(direction_tangents(turn(-20, 0), ahead), 0.36397f, 0)); // To the right.
        EXPECT(is(direction_tangents(turn(0, 10), ahead), 0, 0.17633f)); // Up.
        EXPECT(is(direction_tangents(ahead, turn(10, 0)), 0.17633f, 0)); // The left eye of a canted headset looks outward: ahead lies to its right.
        EXPECT(is(direction_tangents(turn(10, 0), turn(10, 0)), 0, 0));
        EXPECT(is(direction_tangents(turn(-15, 8), turn(-15, 0)), 0, 0.14054f));
        EXPECT(!direction_tangents(turn(170, 0), ahead) && !direction_tangents(Q{}, ahead) && !direction_tangents(Q{NAN, 0, 0, 1}, ahead));
    }

    { // SteamVR without OpenXR: angles, gaze and head positions. The numbers are a Bigscreen Beyond 2's.
        namespace sv = uevr::steamvr;
        const auto l = sv::lens_of({-1.413f, 0.896f, -1.346f, 0.939f}), r = sv::lens_of({-0.915f, 1.393f, -1.332f, 0.958f});
        EXPECT(l.usable() && l.left < 0 && l.right > 0 && l.up > 0.9f && l.up < 1 && l.down < -1.3f);
        const auto near_to = [](float a, float b, float e = 0.003f) { return std::fabs(a - b) < e; };
        const auto a = sv::gaze_tangents(0.224f, 0.178f, l), b = sv::gaze_tangents(-0.207f, 0.163f, r); // What it said for "straight ahead".
        EXPECT(a && b && near_to(a->x, 0) && near_to(a->y, 0) && near_to(b->x, 0) && near_to(b->y, 0));
        EXPECT(near_to(sv::gaze_tangents(1, 1, l)->x, l.right) && near_to(sv::gaze_tangents(1, 1, l)->y, l.up) && near_to(sv::gaze_tangents(-1, -1, l)->x, l.left) && near_to(sv::gaze_tangents(-1, -1, l)->y, l.down));
        EXPECT(!sv::gaze_tangents(1.2f, 0, l) && !sv::gaze_tangents(NAN, 0, l) && !sv::gaze_tangents(0, 0, {}));
        EXPECT(sv::frames_ahead(10, 10) == 0u && sv::frames_ahead(10, 12) == 2u && !sv::frames_ahead(10, 9) && !sv::frames_ahead(10, 15) && !sv::frames_ahead(0, 1) && sv::frames_ahead(0xffffffffu, 1) == 2u);
        // A head that turns and moves steadily: each step lands where it will be, whichever answer it starts from.
        const auto head = [](float t) {
            vr::TrackedDevicePose_t p{}; p.bPoseIsValid = true; const float turn = 3 * t; auto& m = p.mDeviceToAbsoluteTracking.m;
            m[0][0] = std::cos(turn); m[0][2] = std::sin(turn); m[1][1] = 1; m[2][0] = -std::sin(turn); m[2][2] = std::cos(turn); // About the upright axis.
            m[0][3] = 0.5f * t; m[1][3] = 1.7f; m[2][3] = -0.2f * t; p.vVelocity = {{0.5f, 0, -0.2f}}; p.vAngularVelocity = {{0, 3, 0}}; return p;
        };
        const float period = 1 / 90.0f;
        for (uint32_t ahead = 0; ahead <= 3; ++ahead) {
            const auto got = sv::pose_for(head(1), head(1 + period), ahead, period), want = head(1 + ahead * period);
            for (int i = 0; i < 3; ++i) for (int j = 0; j < 4; ++j) { EXPECT(near_to(got.mDeviceToAbsoluteTracking.m[i][j], want.mDeviceToAbsoluteTracking.m[i][j], 1e-4f)); }
        }
        auto lost = head(1 + period); lost.bPoseIsValid = false; EXPECT(sv::pose_for(head(1), lost, 2, period).bPoseIsValid);
        auto odd = head(1); odd.vAngularVelocity = {{NAN, 0, 0}}; odd.vVelocity = {{INFINITY, 0, 0}}; const auto kept = sv::later(odd, period);
        EXPECT(std::isfinite(kept.mDeviceToAbsoluteTracking.m[0][3]) && kept.mDeviceToAbsoluteTracking.m[0][0] == odd.mDeviceToAbsoluteTracking.m[0][0]);
    }

    // The speed test: every change is held for its own frames only, the usual settings before and after, and sums are right.
    {
        auto& test = SpeedTest::get(); auto time = SpeedTest::Clock::now(); SpeedTest::Card card{}; std::array<int, SpeedTest::CHANGES.size()> seen{}; int before{-1}, asked{}; bool done{}; double total{};
        EXPECT(!test.frame(time, [&] { return card; }) && !test.running() && &test.now() == &SpeedTest::CHANGES[0]);
        test.request();
        for (int i = 0; i < 20000 && !done; ++i) {
            const int change = int(&test.now() - SpeedTest::CHANGES.data()); if (change != before) { ++seen[change]; EXPECT(before < 1 || change == 0); before = change; }
            const double ms = change == 1 ? 10 : 16; time += std::chrono::microseconds(int(ms * 1000)); total += ms; card.game += 9; card.all += 11;
            done = test.frame(time, [&] { ++asked; return card; });
        }
        EXPECT(done && !test.running() && &test.now() == &SpeedTest::CHANGES[0] && asked == 2 * SpeedTest::STEPS && total < 65000);
        for (size_t i = 0; i < seen.size(); ++i) {
            const auto& r = test.results()[i]; const double n = r.count, frame = i == 1 ? 10 : 16;
            EXPECT(r.count == (i == 0 ? SpeedTest::STEPS / 2 + 1 : SpeedTest::ROUNDS) && seen[i] == r.count);
            EXPECT(std::fabs(r.frame / n - frame) < 0.01 && std::fabs(r.game / n - 9) < 0.01 && std::fabs(r.others / n - 2) < 0.01 && std::fabs(r.idle / n - (i == 1 ? 0 : 5)) < 0.01);
        }
        EXPECT(test.text().find("no latency limiter: 10.00") != std::string::npos);
    }

    // Script clean-up: no rest while there is work, then a rest until memory has grown or time has passed.
    {
        // Blocks of any size keep what was written into them through growing and shrinking, never overlap, and are used again.
        ScriptMemory memory{};
        struct Block { uint8_t* at; size_t size; uint8_t value; };
        std::vector<Block> blocks{};
        uint32_t seed = 12345;
        const auto random = [&](uint32_t below) { seed = seed * 1664525u + 1013904223u; return (seed >> 8) % below; };
        const auto size_of = [&] { return size_t(1 + (random(8) == 0 ? random(5000) : random(300))); };
        bool intact = true, aligned = true;
        const auto check = [&](const Block& b, size_t size) { for (size_t i = 0; i < size; ++i) { intact = intact && b.at[i] == b.value; } };
        for (int step = 0; step < 200000; ++step) {
            const auto what = random(blocks.size() > 2000 ? 4 : 5);
            if (blocks.empty() || what >= 3) {
                const auto size = size_of();
                Block b{static_cast<uint8_t*>(ScriptMemory::allocate(&memory, nullptr, random(9), size)), size, uint8_t(random(256))};
                aligned = aligned && b.at != nullptr && reinterpret_cast<uintptr_t>(b.at) % 16 == 0;
                std::memset(b.at, b.value, size); blocks.push_back(b);
            } else {
                auto& b = blocks[random(uint32_t(blocks.size()))];
                if (what == 0) {
                    const auto size = size_of(), kept = (std::min)(size, b.size);
                    b.at = static_cast<uint8_t*>(ScriptMemory::allocate(&memory, b.at, b.size, size)); b.size = size;
                    check(b, kept); std::memset(b.at, b.value, size);
                } else {
                    check(b, b.size); intact = intact && ScriptMemory::allocate(&memory, b.at, b.size, 0) == nullptr;
                    b = blocks.back(); blocks.pop_back();
                }
            }
        }
        for (const auto& b : blocks) { check(b, b.size); ScriptMemory::allocate(&memory, b.at, b.size, 0); }
        const auto chunks = memory.chunks();
        void* last{};
        for (int i = 0; i < 100000; ++i) { last = ScriptMemory::allocate(&memory, nullptr, 0, 40); ScriptMemory::allocate(&memory, last, 40, 0); }
        EXPECT(intact); EXPECT(aligned); EXPECT(memory.chunks() == chunks && chunks > 0 && chunks < 60);
    }
    {
        ScriptGcPacer pacer{};
        EXPECT(pacer.due(5000) && pacer.due(4000)); pacer.finished(4000);
        EXPECT(!pacer.due(4000) && !pacer.due(6023) && pacer.due(6024) && pacer.due(10)); pacer.finished(4000);
        int frames = 1; while (!pacer.due(4000) && frames < 1000) { ++frames; }
        EXPECT(frames == int(ScriptGcPacer::LONGEST_REST));
        // Thinly spread while there is time, all of the budget when the memory runs away or nothing is known yet.
        pacer.finished(4000); // Next at 6024.
        EXPECT(ScriptGcPacer{}.share(5000) == 1 && pacer.share(100) == ScriptGcPacer::CALM && pacer.share(6600) == ScriptGcPacer::CALM);
        EXPECT(pacer.share(9036) == 1 && pacer.share(20000) == 1 && pacer.share(8000) > pacer.share(7000) && pacer.share(7000) > ScriptGcPacer::CALM && pacer.share(8000) < 1);
        // Even with a clean-up that needs 40 ms of work and scripts that leave 40 KB a frame, the memory peaks no more than a
        // sixth higher than with all of the budget in every frame.
        const auto peak = [&](bool spread) { size_t used = 6024; for (double left = 40; left > 0; used += 40) { left -= 0.25 * (spread ? pacer.share(used) : 1.0); } return double(used); };
        EXPECT(peak(true) > peak(false) && peak(true) < peak(false) * 7 / 6);
    }

    // The faster DLSS model goes to the views it is meant for and to no other, and leaves no trace in the parameters.
    {
        const ViewSize outer{896, 952}, inner{1072, 1136}, whole{2560, 2720};
        const auto preset = [&](FastDlss where, ViewSize view, ViewSize o, ViewSize i, int feature = 1) {
            FakeNgx p{}; p.values = {{"OutWidth", view.w}, {"OutHeight", view.h}, {"DLSS.Hint.Render.Preset.Quality", 11u}};
            unsigned int seen{};
            { const FastDlssHint hint{feature, &p, where, o, i}; seen = p.values["DLSS.Hint.Render.Preset.Quality"]; EXPECT(hint.used() == (seen == 6) && (!hint.used() || p.values["DLSS.Hint.Render.Preset.DLAA"] == 6)); }
            EXPECT(p.values["DLSS.Hint.Render.Preset.Quality"] == 11 && p.values["DLSS.Hint.Render.Preset.DLAA"] == 0);
            return seen;
        };
        using enum FastDlss;
        EXPECT(preset(SURROUNDINGS, outer, outer, inner) == 6 && preset(SURROUNDINGS, inner, outer, inner) == 11 && preset(SURROUNDINGS, whole, outer, inner) == 11);
        EXPECT(preset(EVERYWHERE, outer, outer, inner) == 6 && preset(EVERYWHERE, inner, outer, inner) == 6 && preset(EVERYWHERE, whole, outer, inner) == 11);
        EXPECT(preset(NOWHERE, outer, outer, inner) == 11 && preset(SURROUNDINGS, outer, outer, outer) == 11 && preset(EVERYWHERE, outer, outer, outer) == 6 && preset(EVERYWHERE, {}, {}, {}) == 11);
        EXPECT(preset(EVERYWHERE, outer, outer, inner, 13) == 11);
        const FastDlssHint none{1, nullptr, EVERYWHERE, outer, inner}; EXPECT(!none.used());
        // Ray Reconstruction outside only: ordinary DLSS for the inner view, nothing else changed, and never by guessing.
        EXPECT(feature_for(13, true, inner, outer, inner) == 1 && feature_for(13, true, outer, outer, inner) == 13 && feature_for(13, false, inner, outer, inner) == 13);
        EXPECT(feature_for(1, true, inner, outer, inner) == 1 && feature_for(13, true, inner, inner, inner) == 13 && feature_for(13, true, {}, outer, {}) == 13 && feature_for(11, true, inner, outer, inner) == 11);
        // The outer views' own level: only below the game's, and only once that is known.
        EXPECT(outer_share(0, 1) == 0 && outer_share(3, 0) == 0 && outer_share(3, 1) == 0.5f && outer_share(1, 0.667f) == 0 && outer_share(3, 0.667f) == 0.5f && outer_share(3, 0.334f) == 0 && outer_share(99, 1) == 0);
        EXPECT(level_number(1) == 5 && level_number(OUTER_LEVELS[1]) == 2 && level_number(OUTER_LEVELS[2]) == 1 && level_number(OUTER_LEVELS[3]) == 0 && level_number(OUTER_LEVELS[4]) == 3);
        // FSR's views: told apart by their size, or by their order where the sizes are alike; calls for other pictures do not count.
        {
            const ViewSize a{940, 940}, b{1130, 1130}, other{512, 512};
            const auto is = [](const std::optional<FsrViews::View>& v, bool inner, uint32_t number) { return v && v->inner == inner && v->number == number; };
            FsrViews views{};
            EXPECT(is(views.next(7, a, a, b), false, 0) && is(views.next(7, b, a, b), true, 0) && !views.next(7, other, a, b) && is(views.next(7, a, a, b), false, 1) && is(views.next(7, b, a, b), true, 1));
            EXPECT(is(views.next(8, a, a, b), false, 0) && is(views.next(8, b, a, b), true, 0) && is(views.next(8, b, a, b), true, 1));
            EXPECT(is(views.next(9, a, a, a), false, 0) && is(views.next(9, a, a, a), true, 0) && is(views.next(9, a, a, a), false, 1) && is(views.next(9, a, a, a), true, 1));
            views.three_views(true);
            EXPECT(is(views.next(10, a, a, a), false, 0) && is(views.next(10, a, a, a), true, 0) && is(views.next(10, a, a, a), true, 1) && !views.next(10, {}, {}, {}));
            FfxUpscale call{}; call.output.w = 800; call.output.h = 600;
            EXPECT((made_size(call) == ViewSize{800, 600})); call.to = a; EXPECT(made_size(call) == a);
            // Balanced outside, whatever the game's level: never above it.
            EXPECT(outer_share(2, 1) == 0.58f && outer_share(2, 0.667f) == 0.58f && outer_share(2, 0.588f) == 0 && outer_share(2, 0.5f) == 0 && outer_share(2, 0.334f) == 0);
        }
        std::array<float, 0x200 / 4> options{};
        EXPECT(find_share_override(options.data()) == nullptr);
        options[0x140 / 4] = 1; options[0x164 / 4] = 90; options[0x180 / 4] = -1; options[0x184 / 4] = options[0x188 / 4] = 1;
        EXPECT(find_share_override(options.data()) == &options[0x180 / 4]);
        options[0x184 / 4] = 0; EXPECT(find_share_override(options.data()) == nullptr);
    }

    // A held controller stays in use without a button; one lying still, or only trembling in the tracking, does not.
    {
        uevr::held_controller::Held held; const std::array<double, 4> level{0, 0, 0, 1}, turned{0, 0.0060, 0, 0.99998};
        EXPECT(!held.moved({1, 1, 1}, level)); // Just seen for the first time.
        int noise{}; for (int i = 0; i < 9000; ++i) { noise += held.moved({1 + 0.0004 * (i % 3 - 1), 1, 1}, level); }
        EXPECT(noise == 0);
        int drift{}; for (int i = 0; i < 900; ++i) { drift += held.moved({1, 1 + 0.00001 * i, 1}, level); }
        EXPECT(drift == 2 || drift == 3);
        held.moved({5, 5, 5}, level); EXPECT(held.moved({5, 5, 5}, turned) && !held.moved({5, 5, 5}, {-turned[0], -turned[1], -turned[2], -turned[3]}));
        EXPECT(!held.moved({std::nan(""), 0, 0}, level));
    }

    // The steady camera: no sway, no sideways recoil, all real turning kept.
    {
        using namespace uevr::steady_camera;
        {
            Place place;
            const auto start = place.steady({383285.0, 571332.0, 2050.0});
            bool still = true;
            for (int i = 0; i < 600; ++i) { const double s = std::sin(i * 0.02); still &= place.steady({383285.0 + 0.08 * s, 571332.0 - 0.15 * s, 2050.0 + 0.07 * s}) == start; }
            EXPECT(still); // Breathing.
            double last = start[0], uneven = 0.0;
            for (int i = 1; i <= 300; ++i) { const auto p = place.steady({383285.0 + i * 4.0, 571332.0, 2050.0}); if (i > 2) { uneven = std::max(uneven, std::fabs(p[0] - last - 4.0)); } last = p[0]; }
            EXPECT(uneven < 1e-6 && std::fabs(last - (383285.0 + 1200.0)) <= Place::SLACK + 1e-6); // Walking.
            const std::array<double, 3> again{383285.0 + 1201.0, 571332.0, 2050.0};
            EXPECT(place.steady(again) == place.steady(again));
            EXPECT((place.steady({1.0, 2.0, 3.0}) == std::array<double, 3>{1.0, 2.0, 3.0})); // Placed elsewhere.
        }
        EXPECT(without_sway(88.3, 88.0) == 88.0 && without_sway(87.6, 88.0) == 88.0 && std::fabs(turn_between(without_sway(179.9, -179.9), -179.9)) < 1e-9);
        EXPECT(without_sway(120.0, 88.0) == 120.0 && std::fabs(without_sway(93.999, 88.0) - 93.999) < 0.01 && std::fabs(without_sway(90.501, 88.0) - 88.0) < 0.01);
        Aim aim; EXPECT(!aim.yaw(0) && aim.without_recoil(10, true, false, 0) == 10);
        aim.came_out(10, 0); EXPECT(aim.yaw(0.01) == 10.0 && !aim.yaw(0.5));
        EXPECT(aim.without_recoil(10.4, true, false, 0.01) == 10);    // A shot.
        aim.came_out(12, 0.01); EXPECT(aim.without_recoil(12.3, false, false, 0.02) == 12); // The head turned meanwhile, the kick goes on.
        aim.came_out(12, 0.02); EXPECT(aim.without_recoil(13, true, true, 0.03) == 13);     // The stick turns while firing.
        aim.came_out(13, 0.03); EXPECT(aim.without_recoil(43, true, false, 0.35) == 43);    // Too long ago to go by.
        aim.came_out(13, 0.4); EXPECT(aim.without_recoil(43, true, false, 0.41) == 43 && aim.without_recoil(13.2, true, false, 0.41) == 13); // The game places the player.
        aim.came_out(13, 1.5); EXPECT(aim.without_recoil(13.2, false, false, 1.51) == 13.2); // Not firing.
    }

    // What the lens hides: never a pixel that is shown, nearly all of what is not, in the eye's own off-centre angles.
    {
        const Lens lens{-1.35f, 0.95f, 1.1f, -1.25f};
        const auto whole = projection(lens.left, lens.right, lens.down, lens.up);
        const uint32_t w = 613, h = 587;
        const auto cover = [&](const HiddenArea& area) {
            std::vector<uint8_t> out(size_t(w) * h);
            for (const auto& r : area.rects) {
                EXPECT(r.x >= 0 && r.y >= 0 && r.w > 0 && r.h > 0 && r.x + r.w <= w && r.y + r.h <= h);
                for (uint32_t y = r.y; y < r.y + r.h && y < h; ++y) for (uint32_t x = r.x; x < r.x + r.w && x < w; ++x) { ++out[size_t(y) * w + x]; }
            }
            return out;
        };
        const auto check = [&](const HiddenArea& area, const Matrix& m, auto&& is_hidden) {
            const auto filled = cover(area); size_t wrong{}, twice{}, hidden{}, n{};
            for (uint32_t y = 0; y < h; ++y) for (uint32_t x = 0; x < w; ++x) {
                const bool wanted = is_hidden(pixel_to_tangents({x + 0.5f, y + 0.5f}, m, w, h)); const auto f = filled[size_t(y) * w + x];
                wrong += f && !wanted; twice += f > 1; hidden += wanted; n += f != 0;
            }
            EXPECT(wrong == 0 && twice == 0 && n > hidden * 8 / 10 && std::fabs(area.share - float(n) / (w * h)) < 1e-4f && area.rects.size() < 400);
        };
        const auto circle = [&](Point t) { return t.x * t.x + t.y * t.y > 1.35f * 1.35f; };
        const auto round = hidden_area({lens, {}}, whole, w, h, 100);
        EXPECT(round.shape == HiddenArea::CIRCLE && round.share > 0.02f); check(round, whole, circle);
        EXPECT(hidden_area({lens, {}}, whole, w, h, 90).share > round.share && hidden_area({lens, {}}, whole, w, h, 200).rects.empty());
        // The same picture drawn wider than the lens shows: the strips around it count as hidden.
        const auto wider = projection(-1.5, 1.5, -1.4, 1.4);
        check(hidden_area({lens, {}}, wider, w, h, 100), wider, [&](Point t) { return circle(t) || t.x < lens.left || t.x > lens.right || t.y > lens.up || t.y < lens.down; });
        // The headset's own shape: a triangle in two corners, wound either way.
        const std::vector<float> corners{lens.left, lens.up, lens.left + 0.8f, lens.up, lens.left, lens.up - 0.7f, lens.right, lens.down, lens.right, lens.down + 0.5f, lens.right - 0.6f, lens.down};
        const auto own = hidden_area({lens, corners}, whole, w, h, 100);
        EXPECT(own.shape == HiddenArea::MESH);
        check(own, whole, [&](Point t) { return (t.x - lens.left) / 0.8f + (lens.up - t.y) / 0.7f < 1 || (lens.right - t.x) / 0.6f + (t.y - lens.down) / 0.5f < 1; });
        const auto rim = hidden_area({lens, corners}, whole, w, h, 100, 18);
        EXPECT(rim.shape == HiddenArea::MESH && rim.share > 0 && rim.share < own.share);
        const auto inner = cover(rim), outer = cover(own); size_t close{};
        for (uint32_t y = 0; y < h; ++y) for (uint32_t x = 0; x < w; ++x) { if (inner[size_t(y) * w + x]) for (int k = -15; k <= 15; k += 3) { const int at = int(x) + k; close += at >= 0 && at < int(w) && !outer[size_t(y) * w + at]; } }
        EXPECT(close == 0);
        // A mesh in other units is not used, a hidden area over half the picture neither, and bad angles give nothing.
        auto pixels = corners; for (auto& v : pixels) { v *= 100; }
        EXPECT(hidden_area({lens, pixels}, whole, w, h, 100).shape == HiddenArea::CIRCLE);
        const std::vector<float> most{lens.left, lens.up, lens.right, lens.up, lens.left, lens.down, lens.right, lens.up, lens.right, lens.down, lens.left, lens.down};
        const auto all = hidden_area({lens, most}, whole, w, h, 100); EXPECT(all.shape == HiddenArea::TOO_LARGE && all.rects.empty());
        EXPECT(hidden_area({{}, {}}, whole, w, h, 100).rects.empty() && hidden_area({{NAN, 1, 1, -1}, {}}, whole, w, h, 100).rects.empty() && hidden_area({lens, {}}, Matrix{}, w, h, 100).rects.empty());
    }

    std::printf("quad views: %d checks, %d failed\n", checks, failures);
    return failures ? 1 : 0;
}
