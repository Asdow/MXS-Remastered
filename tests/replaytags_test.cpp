// replaytags_test.cpp
//   Gamer tags while a saved replay is watched (gamertags.cpp's replay matching, with replayfeed.cpp): the
//   replay found by its chat in the game's log, then played at its own speed for a while from a moment in it -
//   the riders drawn exactly where it has them (all with one skin, as a replay's riders were in the user's
//   report), in a shuffled order each frame; the recording handed to the tags' matcher as far as the replay has
//   played. Each rider drawn: its tag against who it really is.
//     replaytags_test <personal folder> <game log> <replay file name> <track width> [from, s] [seconds] [live]
//   (live: matched as a race being ridden is - each rider's delay guessed: how it was before)
//
//   Build: cl /EHsc /O2 /std:c++17 /DNOMINMAX tests\replaytags_test.cpp src\gamertags.cpp src\replayfeed.cpp
//          src\tilled.cpp src\standings.cpp ole32.lib windowscodecs.lib user32.lib
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "../src/gamertags.h"
#include "../src/replayfeed.h"

namespace mxcam {
void Log(const char* format, ...)
{
    va_list args;
    va_start(args, format);
    printf("    log: ");
    vprintf(format, args);
    printf("\n");
    va_end(args);
}
namespace paths {
std::wstring g_personal;
const wchar_t* PersonalFolder() { return g_personal.c_str(); }
const wchar_t* DataFolder() { return L""; }
const wchar_t* GameFolder() { return L""; }
}  // namespace paths
}  // namespace mxcam

using namespace mxcam;

namespace {
double Steady() { return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
struct Where {
    uint32_t tick;
    float    x, z;
};
std::vector<std::vector<Where>> g_riders;
uint32_t Word(const unsigned char* p) { return p[0] | p[1] << 8 | p[2] << 16 | static_cast<uint32_t>(p[3]) << 24; }
std::string g_bytes;
bool LoadReplay(const std::wstring& path)
{
    std::ifstream in(std::filesystem::path(path), std::ios::binary);
    std::stringstream all;
    all << in.rdbuf();
    g_bytes = all.str();
    std::istringstream text(g_bytes);
    std::string line;
    if (!std::getline(text, line))
        return false;
    const int riders = std::atoi(line.c_str() + line.find(' ') + 1);
    std::getline(text, line);
    for (int i = 0; i < 4 * riders; ++i)
        std::getline(text, line);
    size_t at = static_cast<size_t>(text.tellg());
    g_riders.assign(static_cast<size_t>(riders), {});
    uint32_t previous = 0;
    while (at + 9 <= g_bytes.size()) {
        const unsigned char* h = reinterpret_cast<const unsigned char*>(g_bytes.data() + at);
        const uint32_t length = Word(h) ^ previous;
        if (length > (1u << 20) || h[8] > 63 || at + 9 + length > g_bytes.size())
            break;
        if (h[8] == 1)
            for (uint32_t k = 0; k + 44 <= length; k += 44) {
                const unsigned char* q = h + 9 + k;
                const unsigned slot = q[0];
                const uint32_t t = Word(q + 1);
                const auto Share = [](const unsigned char* r) { return static_cast<float>((r[0] | r[1] << 8 | r[2] << 16) / 16777216.0); };
                if (slot < g_riders.size() && (g_riders[slot].empty() || t > g_riders[slot].back().tick))
                    g_riders[slot].push_back(Where{ t, Share(q + 5), Share(q + 11) });
            }
        at += 9 + length;
        previous = length;
    }
    return true;
}
// Each rider riding at tick (between two of its states), where (world units).
void DrawnAt(double tick, double w, std::vector<std::array<float, 3>>& out, std::vector<int>& slots)
{
    out.clear();
    slots.clear();
    for (size_t s = 0; s < g_riders.size(); ++s) {
        const auto& path = g_riders[s];
        const auto after = std::lower_bound(path.begin(), path.end(), tick, [](const Where& a, double t) { return a.tick < t; });
        if (after == path.end() || after == path.begin() || after->tick - (after - 1)->tick > 128)
            continue;
        const Where &b = *after, &a = *(after - 1);
        const double f = (tick - a.tick) / (double(b.tick) - a.tick);
        // (As the game's riders are found: by their hips - 1.5 units behind and 0.5 beside where the recording
        // has the bike - and a little unsteady from frame to frame.)
        const double dx = (b.x - a.x) * w, dz = (b.z - a.z) * w, len = std::sqrt(dx * dx + dz * dz);
        const double ux = len > 1e-6 ? dx / len : 0.0, uz = len > 1e-6 ? dz / len : 0.0;
        static std::mt19937 jitter(11);
        std::uniform_real_distribution<double> noise(-0.5, 0.5);
        const double x = (a.x + (b.x - a.x) * f) * w - 1.5 * ux - 0.5 * uz + noise(jitter);
        const double z = (a.z + (b.z - a.z) * f) * w - 1.5 * uz + 0.5 * ux + noise(jitter);
        out.push_back({ static_cast<float>(x), 0.0f, static_cast<float>(z) });
        slots.push_back(static_cast<int>(s));
    }
}
}  // namespace

int main(int argc, char** argv)
{
    if (argc < 5) {
        printf("usage: replaytags_test <personal folder> <game log> <replay file name> <track width> [from, s] [seconds]\n");
        return 2;
    }
    paths::g_personal = std::filesystem::path(argv[1]).wstring() + L"\\";
    const std::wstring replay = paths::g_personal + L"demos\\" + std::filesystem::path(argv[3]).wstring();
    const double world = std::atof(argv[4]), from = argc > 5 ? std::atof(argv[5]) : 300.0, seconds = argc > 6 ? std::atof(argv[6]) : 20.0;
    const bool liveWay = argc > 7 && std::string(argv[7]) == "live";
    if (!LoadReplay(replay))
        return printf("can't read the replay\n"), 2;
    // The replay found by its chat (the game's log from its track loading on).
    {
        std::ifstream in(argv[2], std::ios::binary);
        std::stringstream all;
        all << in.rdbuf();
        std::string log = all.str();
        const size_t start = log.rfind("Loading track");
        log = log.substr(start == std::string::npos ? 0 : log.rfind('\n', start) + 1);
        for (size_t at = 0; at < log.size();) {
            size_t end = at;
            for (int n = 0; n < 6 && end < log.size(); ++n) {
                const size_t nl = log.find('\n', end);
                end = nl == std::string::npos ? log.size() : nl + 1;
            }
            replayfeed::NoteLog(log.substr(at, end - at), 0.0);
            replayfeed::Step(Steady(), world);
            at = end;
        }
    }
    gamertags::TestStart(world);
    std::mt19937 shuffle(7);
    std::vector<std::array<float, 3>> drawn;
    std::vector<int> truth;
    std::vector<unsigned> skins;
    size_t fed = 0;
    long long right = 0, wrong = 0, none = 0;
    const double began = Steady();
    double lastStep = -1, lastMatch = -1;
    while (Steady() - began < seconds) {
        const double now = Steady(), tick = (from + (now - began)) * 128.0;
        DrawnAt(tick - 0.1 * 128.0, world, drawn, truth);  // (drawn a tenth of a second off where it's thought to be)
        // (In a shuffled order, each frame.)
        std::vector<size_t> order(drawn.size());
        for (size_t i = 0; i < order.size(); ++i)
            order[i] = i;
        std::shuffle(order.begin(), order.end(), shuffle);
        std::vector<std::array<float, 3>> shown;
        std::vector<int> shownTruth;
        for (size_t i : order) {
            shown.push_back(drawn[i]);
            shownTruth.push_back(truth[i]);
        }
        skins.assign(shown.size(), 234u);
        gamertags::Frame(now, true, reinterpret_cast<const float(*)[3]>(shown.data()), skins.data(), static_cast<int>(shown.size()), -1);
        replayfeed::NoteDrawn(reinterpret_cast<const float(*)[3]>(shown.data()), static_cast<int>(shown.size()), 0.0);
        if (now - lastStep >= 0.04) {
            lastStep = now;
            const replayfeed::Source src = replayfeed::Step(now, world);
            const size_t limit = src.replay ? static_cast<size_t>(std::min<unsigned long long>(src.limit, g_bytes.size())) : 0;
            if (limit > fed) {
                gamertags::TestFeed(g_bytes.data() + fed, limit - fed, now);
                fed = limit;
            }
        }
        if (now - lastMatch >= 0.15) {
            lastMatch = now;
            gamertags::TestMatch(now, 0.0, !liveWay);  // (liveWay: as before - each rider's delay guessed, as live)
        }
        if (now - began > 3.0)  // (the first moments: the replay being found, its riders told apart)
            for (size_t i = 0; i < shown.size(); ++i) {
                const int slot = gamertags::TestSlotOf(static_cast<int>(i));
                if (slot < 0)
                    ++none;
                else if (slot == shownTruth[i])
                    ++right;
                else
                    ++wrong;
            }
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
    }
    const double all = static_cast<double>(right + wrong + none);
    printf("  rider-frames %lld: right %.2f%%  wrong %.3f%%  no tag %.2f%%\n", right + wrong + none, 100.0 * right / all, 100.0 * wrong / all,
           100.0 * none / all);
    const bool ok = all > 0 && wrong / all < 0.002 && none / all < 0.02;
    printf("  [%s] a replay's riders told apart by where it has them as it plays\n", ok ? "PASS" : "FAIL");
    return ok ? 0 : 1;
}
