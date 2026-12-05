// stadiumlights.cpp - see stadiumlights.h.
#include "stadiumlights.h"

#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <thread>
#include <unordered_map>

#include "log.h"
#include "paths.h"
#include "tilled.h"

namespace mxcam {
namespace stadiumlights {
namespace {

// ---- What the game's thread and the reading thread share ----------------------------------------
struct State {
    std::mutex lock;
    std::atomic<bool> on{ false };
    // The heightmap: 0 wanted, 1 handed over (read on the thread), 2 none to be had.
    std::atomic<int> heights{ 0 };
    std::atomic<bool> running{ false };
    unsigned request = 0;           // counted up by each SetHeights (under lock): the thread reads the newest
    std::vector<float> field;       // its heights (under lock), fieldW x fieldH
    int    fieldW = 0, fieldH = 0;
    double low = 0, high = 0, world = 0;
    // Out (under lock).
    std::vector<Lamp> lamps;
    unsigned version = 0;
    std::string track;              // whose lamps they are ("" none)
    std::string note;               // how the last look went, for the report
};
State& TheState()
{
    static State* state = new State;  // (never freed: the thread may still be going as the game closes)
    return *state;
}

// ---- The tracks there are (the thread's) ---------------------------------------------------------
struct Source {                     // a file, loose or in a .saf archive
    std::filesystem::path file;
    unsigned long long    offset = 0, size = 0;
    bool                  whole = true;
};
struct TrackFiles {
    std::string name;               // its folder ("2025OMCN"; a layout "Track/SX")
    std::string hf;                 // terrain.hf (its own, or the folder's above)
    Source      billboards;
    bool        haveBillboards = false;
};
std::vector<TrackFiles> g_catalogue;
bool                    g_catalogued = false;

std::string Lower(std::string s)
{
    for (char& c : s)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string ReadSource(const Source& source, unsigned long long limit = 16ull << 20)
{
    std::ifstream in(source.file, std::ios::binary);
    if (!in)
        return std::string();
    unsigned long long size = source.size;
    if (source.whole) {
        std::error_code e;
        size = std::filesystem::file_size(source.file, e);
        if (e)
            return std::string();
    }
    if (size > limit)
        return std::string();
    in.seekg(static_cast<std::streamoff>(source.offset));
    std::string text(static_cast<size_t>(size), '\0');
    in.read(&text[0], static_cast<std::streamsize>(size));
    text.resize(static_cast<size_t>(in.gcount()));
    return text;
}

// A .saf archive: lines "<size> <path>" up to a line "-", then the files one after another in that order.
void CatalogueArchive(const std::filesystem::path& path)
{
    std::ifstream file(path, std::ios::binary);
    if (!file)
        return;
    std::string header;
    char buffer[65536];
    size_t end = std::string::npos;
    while (end == std::string::npos && header.size() < (16u << 20)) {
        file.read(buffer, sizeof buffer);
        const std::streamsize got = file.gcount();
        if (got <= 0)
            break;
        header.append(buffer, static_cast<size_t>(got));
        const size_t at = header.find("\n-\n");
        if (at != std::string::npos)
            end = at + 3;
        else if (header.rfind("-\n", 0) == 0)
            end = 2;
    }
    if (end == std::string::npos)
        return;
    std::unordered_map<std::string, std::string> hfs;         // folder -> terrain.hf
    std::unordered_map<std::string, Source>      billboards;  // folder -> billboards
    unsigned long long offset = end;
    for (size_t pos = 0; pos + 2 < end;) {
        const size_t nl = header.find('\n', pos);
        if (nl == std::string::npos || nl >= end)
            break;
        const std::string line = header.substr(pos, nl - pos);
        pos = nl + 1;
        char* after = nullptr;
        const unsigned long long size = std::strtoull(line.c_str(), &after, 10);
        if (!after || *after != ' ')
            break;
        const std::string name = after + 1;
        const auto Folder = [&name](size_t suffix) { return name.substr(0, name.size() - suffix); };
        if (name.size() > 11 && name.compare(name.size() - 11, 11, "/terrain.hf") == 0 && size < 4096)
            hfs[Folder(11)] = ReadSource(Source{ path, offset, size, false });
        else if (name.size() > 11 && name.compare(name.size() - 11, 11, "/billboards") == 0)
            billboards[Folder(11)] = Source{ path, offset, size, false };
        offset += size;
    }
    std::unordered_map<std::string, bool> seen;
    const auto Add = [&](const std::string& folder) {
        if (seen[folder])
            return;
        seen[folder] = true;
        TrackFiles t;
        t.name = folder;
        for (std::string up = folder; !up.empty();) {  // (a layout inside a track: the folder's above)
            if (t.hf.empty()) {
                const auto h = hfs.find(up);
                if (h != hfs.end())
                    t.hf = h->second;
            }
            if (!t.haveBillboards) {
                const auto b = billboards.find(up);
                if (b != billboards.end()) {
                    t.billboards = b->second;
                    t.haveBillboards = true;
                }
            }
            const size_t slash = up.rfind('/');
            up = slash == std::string::npos ? std::string() : up.substr(0, slash);
        }
        if (!t.hf.empty())
            g_catalogue.push_back(std::move(t));
    };
    for (const auto& h : hfs)
        Add(h.first);
    for (const auto& b : billboards)
        Add(b.first);
}

void CatalogueFolder(const wchar_t* folder)
{
    if (!folder || !folder[0])
        return;
    std::error_code error;
    for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::path(folder), error)) {
        std::error_code e;
        if (entry.is_directory(e)) {
            const std::filesystem::path hf = entry.path() / "terrain.hf";
            if (!std::filesystem::is_regular_file(hf, e))
                continue;
            TrackFiles t;
            t.name = entry.path().filename().u8string();
            t.hf = ReadSource(Source{ hf });
            const std::filesystem::path billboards = entry.path() / "billboards";
            if (std::filesystem::is_regular_file(billboards, e)) {
                t.billboards = Source{ billboards };
                t.haveBillboards = true;
            }
            g_catalogue.push_back(std::move(t));
        } else if (entry.is_regular_file(e) && Lower(entry.path().extension().u8string()) == ".saf") {
            CatalogueArchive(entry.path());
        }
    }
}

void Catalogue()
{
    if (g_catalogued)
        return;
    g_catalogued = true;
    CatalogueFolder(paths::GameFolder());
    CatalogueFolder(paths::PersonalFolder());
    Log("stadium lights: %d tracks found (folders and .saf archives)", static_cast<int>(g_catalogue.size()));
}

// Every track whose heightmap this is (its terrain.hf: 2^(n+1) texels at its spacing, its lowest and highest
// point). Several when a terrain carries several layouts.
std::vector<const TrackFiles*> Identify(double world, int width, double low, double high)
{
    std::vector<const TrackFiles*> all;
    for (const TrackFiles& t : g_catalogue) {
        int n = 0;
        double spacing = 0, lo = 0, hi = 0;
        if (sscanf_s(t.hf.c_str(), "%d %lf %lf %lf", &n, &spacing, &lo, &hi) != 4 || n < 4 || n > 14)
            continue;
        const int dim = 2 << n;
        if (world > 0 && std::fabs(spacing * dim - world) > 1e-3 * world)
            continue;
        if (width != dim && width != dim + 1)
            continue;
        const double tolerance = 0.02 + 1e-4 * std::fabs(hi - lo);
        if (std::fabs(lo - low) > tolerance || std::fabs(hi - high) > tolerance)
            continue;
        all.push_back(&t);
    }
    return all;
}

// ---- A track's lamps ----------------------------------------------------------------------------
// What a texture is, as a light: its colour (linear, brightest channel 1), or not a light at all.
struct LampLook {
    bool  light = false;
    float r = 1, g = 1, b = 1;
};
std::map<std::string, LampLook> g_looks;  // (by its name in the billboards file; kept across tracks)

LampLook LookOf(const std::string& texture)
{
    const auto found = g_looks.find(texture);
    if (found != g_looks.end())
        return found->second;
    LampLook look;
    const std::string lower = Lower(texture);
    const size_t slash = lower.find_last_of("/\\");
    const std::string file = slash == std::string::npos ? lower : lower.substr(slash + 1);
    const bool flare = file.find("flare") != std::string::npos;
    const bool named = flare || file.find("light") != std::string::npos || file.find("lamp") != std::string::npos ||
                       file.find("glow") != std::string::npos;
    if (named) {
        std::string wanted = texture;
        if (!wanted.empty() && wanted[0] == '@')
            wanted.erase(0, 1);
        const std::string bytes = tilled::ReadGameFile(wanted);
        double rgb[3] = { 1, 1, 1 }, coverage = 0;
        const bool read = !bytes.empty() && tilled::PictureColour(bytes, rgb, coverage);
        const double top = std::max(rgb[0], std::max(rgb[1], rgb[2]));
        // A glow: mostly see-through (a soft spot in the middle of it) and bright. A flare that can't be read
        // (scrambled) is taken for a white one; anything else named so ("lighthorse") has to look like one.
        const bool glowLike = read && coverage < 0.3 && top > 0.35;
        look.light = flare ? (!read || glowLike) : glowLike;
        if (read && top > 0) {
            look.r = static_cast<float>(rgb[0] / top);
            look.g = static_cast<float>(rgb[1] / top);
            look.b = static_cast<float>(rgb[2] / top);
        }
        Log("stadium lights: %s: %s%s (%.2f %.2f %.2f, %.0f%% opaque)", texture.c_str(), look.light ? "a light" : "not a light",
            read ? "" : " (not read)", look.r, look.g, look.b, coverage * 100.0);
    }
    g_looks[texture] = look;
    return look;
}

struct Ground {
    const std::vector<float>* field = nullptr;
    int    w = 0, h = 0;
    double spacing = 0;
    double At(double x, double z) const
    {
        if (!field || w < 2 || h < 2 || spacing <= 0)
            return 0.0;
        const double fx = Clamp(x / spacing, 0.0, w - 1.001), fz = Clamp(z / spacing, 0.0, h - 1.001);
        const int i = static_cast<int>(fx), j = static_cast<int>(fz);
        const double tx = fx - i, tz = fz - j;
        const auto H = [&](int a, int b) { return static_cast<double>((*field)[static_cast<size_t>(b) * w + a]); };
        return (H(i, j) * (1 - tx) + H(i + 1, j) * tx) * (1 - tz) + (H(i, j + 1) * (1 - tx) + H(i + 1, j + 1) * tx) * tz;
    }
    static double Clamp(double v, double a, double b) { return v < a ? a : v > b ? b : v; }
};

// The lamps of a billboards file: "[x y z] size aspect texture" a line (x, z on the map; y the foot's
// height off the ground; size its height, aspect its width over that).
std::vector<Lamp> ParseLamps(const std::string& text, const Ground& ground, double world, int& billboards)
{
    struct Found {
        Lamp        lamp;
        std::string texture;
        bool        outside = false;  // off the map's square
    };
    std::vector<Found> found;
    billboards = 0;
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos)
            end = text.size();
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        double x = 0, y = 0, z = 0, size = 0, aspect = 0;
        int used = 0;
        if (sscanf_s(line.c_str(), " [%lf %lf %lf] %lf %lf %n", &x, &y, &z, &size, &aspect, &used) != 5 || used <= 0)
            continue;
        ++billboards;
        std::string texture = line.substr(static_cast<size_t>(used));
        const size_t space = texture.find_first_of(" \t\r");
        if (space != std::string::npos)
            texture.resize(space);
        if (texture.empty() || size <= 0)
            continue;
        const LampLook look = LookOf(texture);
        if (!look.light)
            continue;
        Found f;
        const double under = ground.At(x, z);
        f.lamp.x = static_cast<float>(x);
        f.lamp.z = static_cast<float>(z);
        f.lamp.y = static_cast<float>(under + y + 0.5 * size);
        f.lamp.size = static_cast<float>(size * std::sqrt(std::max(aspect, 0.05)));  // (as big as it is wide and tall)
        f.lamp.ground = static_cast<float>(under);
        f.lamp.r = look.r;
        f.lamp.g = look.g;
        f.lamp.b = look.b;
        f.texture = texture;
        const double edge = world > 0 ? 0.02 * world : 20.0;
        f.outside = x < -edge || z < -edge || (world > 0 && (x > world + edge || z > world + edge));
        found.push_back(std::move(f));
    }
    // Off the map, a lamp is a track builder's sample of its billboards, parked out of the way (-200 -200,
    // -194 87, a row of one of each at x -100) - unless it's one of a row of the same lamp (another of
    // its picture 1 to 80 units off): a stadium's roof reaches far past the map's square, its lights with
    // it (Seattle's hang 270 units out, Daytona's 200 past its far edge). (Two samples on the very same
    // spot are still samples.)
    std::vector<Lamp> lamps;
    for (size_t i = 0; i < found.size(); ++i) {
        bool keep = !found[i].outside;
        for (size_t j = 0; j < found.size() && !keep; ++j) {
            if (j == i || found[j].texture != found[i].texture)
                continue;
            const double d = std::hypot(found[j].lamp.x - found[i].lamp.x, found[j].lamp.z - found[i].lamp.z);
            keep = d >= 1.0 && d <= 80.0;
        }
        if (keep)
            lamps.push_back(found[i].lamp);
    }
    return lamps;
}

// Tests: MXCAM_TEST_LAMPS="x y z size[ r g b];..." - these lamps (their middles, world) whatever the track.
bool TestLamps(std::vector<Lamp>& out)
{
    static const std::string text = [] {
        char buffer[4096] = "";
        return GetEnvironmentVariableA("MXCAM_TEST_LAMPS", buffer, sizeof buffer) > 0 ? std::string(buffer) : std::string();
    }();
    if (text.empty())
        return false;
    out.clear();
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find(';', at);
        if (end == std::string::npos)
            end = text.size();
        Lamp l;
        const int got = sscanf_s(text.substr(at, end - at).c_str(), "%f %f %f %f %f %f %f", &l.x, &l.y, &l.z, &l.size, &l.r, &l.g, &l.b);
        if (got >= 4) {
            l.ground = l.y - 0.4f * l.size;
            out.push_back(l);
        }
        at = end + 1;
    }
    return true;
}

// ---- The thread -----------------------------------------------------------------------------------
void Work()
{
    State& s = TheState();
    unsigned done = 0;
    for (;;) {
        std::vector<float> field;
        int fw = 0, fh = 0;
        double low = 0, high = 0, world = 0;
        unsigned request = 0;
        {
            const std::lock_guard<std::mutex> hold(s.lock);
            if (s.request == done) {
                s.running = false;
                return;
            }
            request = s.request;
            field = s.field;
            fw = s.fieldW;
            fh = s.fieldH;
            low = s.low;
            high = s.high;
            world = s.world;
        }
        if (fw <= 0 && GetEnvironmentVariableA("MXCAM_TEST_LIGHTS_TRACK", nullptr, 0) == 0) {
            done = request;  // (another track loading: nothing to read till its heightmap comes)
            continue;
        }
        Catalogue();
        // (MXCAM_TEST_LIGHTS_TRACK=<folder>: that track, whatever the heightmap - flat ground at 0.)
        static const std::string testTrack = [] {
            char buffer[512] = "";
            return GetEnvironmentVariableA("MXCAM_TEST_LIGHTS_TRACK", buffer, sizeof buffer) > 0 ? std::string(buffer) : std::string();
        }();
        std::vector<const TrackFiles*> tracks;
        if (!testTrack.empty()) {
            for (const TrackFiles& t : g_catalogue)
                if (Lower(t.name) == Lower(testTrack))
                    tracks.push_back(&t);
            field.clear();
        } else {
            tracks = Identify(world, fw, low, high);
        }
        // The one with lamps (a terrain's layouts share their billboards, as a rule; if not, the most lamps).
        std::vector<Lamp> best;
        std::string bestName, names;
        for (const TrackFiles* t : tracks) {
            names += (names.empty() ? "" : ", ") + t->name;
            if (!t->haveBillboards)
                continue;
            int n = 0;
            double spacing = 0, lo = 0, hi = 0;
            sscanf_s(t->hf.c_str(), "%d %lf %lf %lf", &n, &spacing, &lo, &hi);
            Ground ground;
            if (!field.empty()) {
                ground.field = &field;
                ground.w = fw;
                ground.h = fh;
                ground.spacing = spacing > 0 ? spacing : (fw > 0 ? world / fw : 0);
            }
            int billboards = 0;
            std::vector<Lamp> lamps = ParseLamps(ReadSource(t->billboards), ground, world, billboards);
            Log("stadium lights: %s: %d of its %d billboards are lights", t->name.c_str(), static_cast<int>(lamps.size()), billboards);
            if (lamps.size() > best.size()) {
                best.swap(lamps);
                bestName = t->name;
            }
        }
        char note[512];
        if (tracks.empty())
            snprintf(note, sizeof note, "the track wasn't found among the %d known (its heightmap %d wide, %.4f..%.4f)",
                     static_cast<int>(g_catalogue.size()), fw, low, high);
        else if (best.empty())
            snprintf(note, sizeof note, "%s: no lights among its billboards", names.c_str());
        else
            snprintf(note, sizeof note, "%s: %d lights", bestName.c_str(), static_cast<int>(best.size()));
        Log("stadium lights: %s", note);
        {
            const std::lock_guard<std::mutex> hold(s.lock);
            if (s.request == request) {  // (not if another track came meanwhile: that's read next)
                s.lamps.swap(best);
                s.track = bestName;
                s.note = note;
                ++s.version;
            }
        }
        done = request;
    }
}

}  // namespace

void Frame(bool on)
{
    State& s = TheState();
    s.on = on;
    if (!on)
        return;
    std::vector<Lamp> test;
    static bool tested = false;
    if (!tested && TestLamps(test)) {
        tested = true;
        const std::lock_guard<std::mutex> hold(s.lock);
        s.lamps.swap(test);
        s.track = "(test)";
        s.note = "MXCAM_TEST_LAMPS";
        ++s.version;
        s.heights = 2;
        Log("stadium lights: %d test lamps", static_cast<int>(s.lamps.size()));
    }
}

void NewTrack()
{
    State& s = TheState();
    if (s.track == "(test)")
        return;
    s.heights = 0;
    const std::lock_guard<std::mutex> hold(s.lock);
    ++s.request;  // (a read still going is for the track before: not taken)
    s.field.clear();
    if (!s.lamps.empty() || !s.track.empty()) {
        s.lamps.clear();
        s.track.clear();
        ++s.version;
    }
    s.note = "another track loading";  // (its heightmap comes with SetHeights, which starts the reading)
}

bool WantsHeights()
{
    const State& s = TheState();
    return s.on && s.heights == 0;
}

void SetHeights(std::vector<float> field, int width, int height, double low, double high, double world)
{
    State& s = TheState();
    if (width <= 0) {
        s.heights = 2;
        const std::lock_guard<std::mutex> hold(s.lock);
        s.note = "the game's heightmap couldn't be read";
        return;
    }
    s.heights = 1;
    bool start = false;
    {
        const std::lock_guard<std::mutex> hold(s.lock);
        s.field = std::move(field);
        s.fieldW = width;
        s.fieldH = height;
        s.low = low;
        s.high = high;
        s.world = world;
        ++s.request;
        if (!s.running) {
            s.running = true;
            start = true;
        }
    }
    if (start) {
        std::thread worker([] {
#ifdef _WIN32
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#endif
            Work();
        });
        worker.detach();
    }
}

bool Lamps(std::vector<Lamp>& out, unsigned& version)
{
    State& s = TheState();
    std::unique_lock<std::mutex> hold(s.lock, std::try_to_lock);
    if (!hold.owns_lock() || s.version == version)
        return s.version != 0 && !out.empty();
    out = s.lamps;
    version = s.version;
    return !out.empty();
}

void Report()
{
    State& s = TheState();
    const std::lock_guard<std::mutex> hold(s.lock);
    Log("stadium lights: F11: %s; %s%d lamps (heightmap %s)", s.on ? "on" : "off", s.note.empty() ? "" : (s.note + "; ").c_str(),
        static_cast<int>(s.lamps.size()), s.heights == 0 ? "wanted" : s.heights == 1 ? "read" : "not to be had");
    for (size_t i = 0; i < s.lamps.size() && i < 8; ++i) {
        const Lamp& l = s.lamps[i];
        Log("stadium lights: F11: lamp %zu at %.1f %.1f %.1f (ground %.1f), size %.1f, colour %.2f %.2f %.2f", i + 1, l.x, l.y, l.z,
            l.ground, l.size, l.r, l.g, l.b);
    }
}

}  // namespace stadiumlights
}  // namespace mxcam
