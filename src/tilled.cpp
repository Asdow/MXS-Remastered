// tilled.cpp - see tilled.h.
#include "tilled.h"

#include <windows.h>
#ifdef _WIN32
#include <wincodec.h>
#pragma comment(lib, "windowscodecs.lib")
#else
#include "linux/third_party/stb_image.h"
#endif
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <fstream>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>

#include "log.h"
#include "paths.h"

namespace mxcam {
namespace tilled {

static double TestWorld();  // (below: the tests' track)

namespace {

constexpr int    kTiles    = kSize / kTile;
constexpr int    kOwn      = -1;    // your own rider's number (the recording's are positive)
constexpr double kReach    = 11.0;  // m: how far each side of a line it's learnt
constexpr double kStep     = 1.5;   // m: a path's points at least this far apart (nearer: not moved on)
constexpr double kJump     = 30.0;  // m: further than this in one step: gone elsewhere (a reset, a respawn)
constexpr double kGap      = 2.0;   // s: longer than this unseen: its path starts again
constexpr double kSamePass = 6.0;   // s: the same rider back at a place sooner than this is still the same pass
constexpr int    kDecals   = -2;    // a texel's rows from the track's own decals (riding leaves it alone)

struct Sample {
    int    rider;
    double x, z, t;
};

struct State {
    std::mutex lock;
    // The map (kSize x kSize, row by row: z down the rows, x along them).
    std::vector<float>    across;  // game units: how far left (+) or right (-) of its line
    std::vector<uint8_t>  sure;    // 0..255: how surely (eased out to the reach's end)
    std::vector<int>      who;     // the rider whose line it is (0: nobody's yet)
    std::vector<float>    when;    // that rider's time there
    std::vector<uint8_t>  dirty;   // per tile: changed since uploaded
    int                   dirtyCount = 0;
    double                texel = 0;       // game units
    std::atomic<double>   texelNow{ 0.0 }; // (the same, 0 while there's no map: read without the lock)
    std::atomic<unsigned> generation{ 1 };
    // In.
    std::vector<Sample> queue;
    std::atomic<double> world{ 0.0 }, metre{ 3.28084 };
    std::atomic<bool>   on{ false }, running{ false }, forget{ false };
    // The loaded track's heightmap (SetHeights): which track it is. heights: 0 wanted, 1 known, 2 none to be had.
    std::atomic<int>    heights{ 0 }, heightsWidth{ 0 };
    std::atomic<double> paintYellow{ -1.0 };  // the track's own paint's yellow (PaintYellow; -1 not known)
    std::atomic<double> heightsLow{ 0.0 }, heightsHigh{ 0.0 };
    std::vector<float>  field;              // the heights themselves (SetHeightField; under lock), fieldW x fieldH
    int                 fieldW = 0, fieldH = 0;
    // Counts, for the report.
    std::atomic<long long> segments{ 0 }, samples{ 0 };
};
// (Never freed: the thread may still be going as the game closes.)
State& TheState()
{
    static State* state = new State;
    return *state;
}

// ---- The thread's own ----------------------------------------------------------------------------
struct Last {
    double x = 0, z = 0, t = -1e9;
};
std::unordered_map<int, Last> g_last;  // each rider's path's last point (the thread's)
double                        g_builtFor = 0;

// The map made for the track's width (State::lock held).
void Build(State& s, double world)
{
    const size_t n = static_cast<size_t>(kSize) * kSize;
    s.across.assign(n, 0.0f);
    s.sure.assign(n, 0);
    s.who.assign(n, 0);
    s.when.assign(n, 0.0f);
    s.dirty.assign(static_cast<size_t>(kTiles) * kTiles, 0);
    s.dirtyCount = 0;
    s.texel = world / kSize;
    s.texelNow = s.texel;
    s.paintYellow = -1.0;
    ++s.generation;
    g_builtFor = world;
    g_last.clear();
}

// ---- Where the ground is flat enough to till (the thread's) -----------------------------------------
// A track's crew tills the flat of the track: not the berms (banked), not up a jump's face - the rows let
// go as the ground tilts from 8 to 16 degrees (the main track's rollers and bumps under that), over its
// slope across ~2 heightmap texels each way. Per map texel, 0..1 (empty: no heights - flat everywhere).
std::vector<float> g_flat;

void MakeFlat(State& s, double world)
{
    std::vector<float> field;
    int fw = 0, fh = 0;
    {
        const std::lock_guard<std::mutex> hold(s.lock);
        field = s.field;
        fw = s.fieldW;
        fh = s.fieldH;
    }
    g_flat.clear();
    if (fw < 8 || fh < 8 || field.size() != static_cast<size_t>(fw) * fh || world <= 0)
        return;
    const double spacing = world / fw;  // (the game's heightmap: its terrain.hf's 2^(n+1) texels across the world)
    const auto H = [&](int i, int j) {
        i = std::min(std::max(i, 0), fw - 1);
        j = std::min(std::max(j, 0), fh - 1);
        return static_cast<double>(field[static_cast<size_t>(j) * fw + i]);
    };
    // Its slope (rise over run) at each heightmap texel, over two each way.
    std::vector<float> slope(field.size());
    for (int j = 0; j < fh; ++j)
        for (int i = 0; i < fw; ++i) {
            const double gx = (H(i + 2, j) - H(i - 2, j)) / (4.0 * spacing), gz = (H(i, j + 2) - H(i, j - 2)) / (4.0 * spacing);
            slope[static_cast<size_t>(j) * fw + i] = static_cast<float>(std::sqrt(gx * gx + gz * gz));
        }
    const double lo = std::tan(8.0 * 3.14159265358979 / 180.0), hi = std::tan(16.0 * 3.14159265358979 / 180.0);
    const double texel = world / kSize;
    g_flat.assign(static_cast<size_t>(kSize) * kSize, 1.0f);
    long long steep = 0;
    for (int j = 0; j < kSize; ++j)
        for (int i = 0; i < kSize; ++i) {
            // (Its slope there, between the heightmap's texels.)
            const double hx = (i + 0.5) * texel / spacing, hz = (j + 0.5) * texel / spacing;
            const int i0 = std::min(std::max(static_cast<int>(std::floor(hx)), 0), fw - 2), j0 = std::min(std::max(static_cast<int>(std::floor(hz)), 0), fh - 2);
            const double fx = std::min(std::max(hx - i0, 0.0), 1.0), fz = std::min(std::max(hz - j0, 0.0), 1.0);
            const auto S = [&](int a, int b) { return static_cast<double>(slope[static_cast<size_t>(b) * fw + a]); };
            const double sl = (S(i0, j0) * (1 - fx) + S(i0 + 1, j0) * fx) * (1 - fz) + (S(i0, j0 + 1) * (1 - fx) + S(i0 + 1, j0 + 1) * fx) * fz;
            const double t = std::min(std::max((sl - lo) / (hi - lo), 0.0), 1.0);
            const float flat = static_cast<float>(1.0 - t * t * (3.0 - 2.0 * t));
            g_flat[static_cast<size_t>(j) * kSize + i] = flat;
            steep += flat < 0.5f ? 1 : 0;
        }
    Log("tilled dirt: the ground's slope from its heightmap (%d x %d, %.2f units a texel): %.1f%% of the track's square too steep to till "
        "(berms, jump faces, hills)", fw, fh, spacing, 100.0 * static_cast<double>(steep) / (static_cast<double>(kSize) * kSize));
}

float FlatAt(size_t k) { return g_flat.empty() || k >= g_flat.size() ? 1.0f : g_flat[k]; }

// ---- The rows already there: from the track's own decals (the thread's) ----------------------------
// A track is painted with decals, laid in strokes as the builder drags the brush - along the track for
// its surface and ruts, any way at all for grass and fills - and drawn in the file's order, each over
// the ones before. So the stroke last laid over a place is the one seen there, and the way it went is the
// way the track goes there. Which track is loaded: the one whose terrain.hf (its heightmap's size,
// spacing, lowest and highest point) is the game's heightmap's (SetHeights).

struct Source {                // a file, loose or in a .saf archive
    std::filesystem::path file;
    unsigned long long    offset = 0, size = 0;
    bool                  whole = true;
};
struct TrackFiles {
    std::string name;
    std::string hf;            // terrain.hf (its own, or the folder's above: a layout inside a track)
    Source      decals;
    bool        haveDecals = false;
    Source      gates;         // timing_gates (its own folder's: a layout has its own)
    bool        haveGates = false;
};
std::vector<TrackFiles> g_catalogue;
bool                    g_catalogued = false;
unsigned                g_decalsFor = 0;   // the map (generation) the decals were laid on
std::string             g_laidTrack;       // whose decals they were ("": none - rows from riding)
bool                    g_pending = false; // another track (or the same again) on its way: the map kept till it's known

void CatalogueFolder(const wchar_t* folder);

void Catalogue()
{
    if (g_catalogued)
        return;
    g_catalogued = true;
    CatalogueFolder(paths::GameFolder());
    CatalogueFolder(paths::PersonalFolder());
    Log("tilled dirt: %d tracks found (folders and .saf archives)", static_cast<int>(g_catalogue.size()));
}

std::string ReadSource(const Source& source, unsigned long long limit = 64ull << 20)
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
    std::unordered_map<std::string, std::string> hfs;     // folder -> terrain.hf
    std::unordered_map<std::string, Source>      decals;  // folder -> decals
    std::unordered_map<std::string, Source>      gates;   // folder -> timing_gates
    unsigned long long offset = end;
    size_t pos = 0;
    while (pos + 2 < end) {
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
        if (name.size() > 11 && name.compare(name.size() - 11, 11, "/terrain.hf") == 0 && size < 4096) {
            Source s{ path, offset, size, false };
            hfs[Folder(11)] = ReadSource(s);
        } else if (name.size() > 7 && name.compare(name.size() - 7, 7, "/decals") == 0) {
            decals[Folder(7)] = Source{ path, offset, size, false };
        } else if (name.size() > 13 && name.compare(name.size() - 13, 13, "/timing_gates") == 0) {
            gates[Folder(13)] = Source{ path, offset, size, false };
        }
        offset += size;
    }
    std::unordered_map<std::string, bool> seen;
    const auto Add = [&](const std::string& folder) {
        if (seen[folder])
            return;
        seen[folder] = true;
        TrackFiles t;
        t.name = folder;
        for (std::string up = folder; !up.empty() && t.hf.empty();) {
            const auto h = hfs.find(up);
            if (h != hfs.end())
                t.hf = h->second;
            const size_t slash = up.rfind('/');
            up = slash == std::string::npos ? std::string() : up.substr(0, slash);
        }
        for (std::string up = folder; !up.empty() && !t.haveDecals;) {
            const auto d = decals.find(up);
            if (d != decals.end()) {
                t.decals = d->second;
                t.haveDecals = true;
            }
            const size_t slash = up.rfind('/');
            up = slash == std::string::npos ? std::string() : up.substr(0, slash);
        }
        const auto g = gates.find(folder);
        if (g != gates.end()) {
            t.gates = g->second;
            t.haveGates = true;
        }
        if (!t.hf.empty())
            g_catalogue.push_back(std::move(t));
    };
    for (const auto& h : hfs)
        Add(h.first);
    for (const auto& d : decals)
        Add(d.first);
    for (const auto& g : gates)
        Add(g.first);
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
            t.name = entry.path().filename().string();
            t.hf = ReadSource(Source{ hf });
            const std::filesystem::path decals = entry.path() / "decals";
            if (std::filesystem::is_regular_file(decals, e)) {
                t.decals = Source{ decals };
                t.haveDecals = true;
            }
            const std::filesystem::path gates = entry.path() / "timing_gates";
            if (std::filesystem::is_regular_file(gates, e)) {
                t.gates = Source{ gates };
                t.haveGates = true;
            }
            g_catalogue.push_back(std::move(t));
        } else if (entry.is_regular_file(e)) {
            std::string ext = entry.path().extension().string();
            for (char& c : ext)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            if (ext == ".saf")
                CatalogueArchive(entry.path());
        }
    }
}

// The track whose heightmap this is (null: none known).
// Every track whose heightmap this is: a terrain can carry several layouts (MX, SX, a compound), each its
// own folder with its own timing gates, all with the same terrain.hf and decals.
std::vector<const TrackFiles*> IdentifyAll(double world, int width, double low, double high)
{
    std::vector<const TrackFiles*> all;
    for (const TrackFiles& t : g_catalogue) {
        int n = 0;
        double spacing = 0, lo = 0, hi = 0;
        if (sscanf_s(t.hf.c_str(), "%d %lf %lf %lf", &n, &spacing, &lo, &hi) != 4 || n < 4 || n > 14)
            continue;
        const int dim = 2 << n;
        if (std::fabs(spacing * dim - world) > 1e-3 * world || (width != dim && width != dim + 1))
            continue;
        const double tolerance = 0.02 + 1e-4 * std::fabs(hi - lo);
        if (std::fabs(lo - low) > tolerance || std::fabs(hi - high) > tolerance)
            continue;
        all.push_back(&t);
    }
    return all;
}

// The one to take the decals from (null: none known).
const TrackFiles* Identify(double world, int width, double low, double high)
{
    const TrackFiles* best = nullptr;
    for (const TrackFiles* t : IdentifyAll(world, width, low, high))
        if (!best || (t->haveDecals && !best->haveDecals))
            best = t;
    return best;
}

// ---- The main track's own line: through its timing gates, along its paint ---------------------------
// A track's timing_gates file: "startinggate:" the start slots ("[x y z] angle"), "checkpoints:" each gate
// ("<reach each side> [x y z] [the way through it]"), and the order a first lap and every other lap take
// them in ("firstlap:", "normallap:").
struct Gate {
    double x = 0, z = 0, reach = 0, vx = 0, vz = 0;
};
struct Lap {
    std::vector<Gate> gates;
    std::vector<int>  first, normal;
    bool              haveStart = false;
    double            startX = 0, startZ = 0;
};

bool ParseLap(const std::string& text, Lap& lap)
{
    enum { kNone, kStart, kGates, kFirst, kNormal } part = kNone;
    int startCount = 0;
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos)
            end = text.size();
        std::string line = text.substr(at, end - at);
        at = end + 1;
        while (!line.empty() && (line.back() == '\r' || line.back() == ' '))
            line.pop_back();
        if (line.empty())
            continue;
        if (line.rfind("startinggate:", 0) == 0) { part = kStart; continue; }
        if (line.rfind("checkpoints:", 0) == 0) { part = kGates; continue; }
        if (line.rfind("firstlap:", 0) == 0) { part = kFirst; continue; }
        if (line.rfind("normallap:", 0) == 0) { part = kNormal; continue; }
        if (part == kStart) {
            double x = 0, y = 0, z = 0;
            if (sscanf_s(line.c_str(), "[%lf %lf %lf]", &x, &y, &z) == 3) {
                lap.startX += x;
                lap.startZ += z;
                ++startCount;
            }
        } else if (part == kGates) {
            Gate g;
            double y = 0, vy = 0;
            if (sscanf_s(line.c_str(), "%lf [%lf %lf %lf] [%lf %lf %lf]", &g.reach, &g.x, &y, &g.z, &g.vx, &vy, &g.vz) == 7) {
                const double l = std::sqrt(g.vx * g.vx + g.vz * g.vz);
                if (l > 1e-9) {
                    g.vx /= l;
                    g.vz /= l;
                }
                lap.gates.push_back(g);
            }
        } else if (part == kFirst || part == kNormal) {
            std::vector<int>& list = part == kFirst ? lap.first : lap.normal;
            const char* p = line.c_str();
            char* next = nullptr;
            for (long v = std::strtol(p, &next, 10); next != p; p = next, v = std::strtol(p, &next, 10))
                if (v >= 0 && v < static_cast<long>(lap.gates.size()) && (list.empty() || list.back() != v))
                    list.push_back(static_cast<int>(v));
        }
    }
    if (startCount > 0) {
        lap.haveStart = true;
        lap.startX /= startCount;
        lap.startZ /= startCount;
    }
    return lap.normal.size() >= 2;
}

// The track's line from gate to gate, along the way its paint goes (c, s, w: the smoothed doubled way and
// how much was painted - see RowsFromDecals), drawn toward the next gate a little all along and fully
// near it; when it can't find the gate that way (a stroke leading off into another part of the track),
// again drawn harder, and in the end a straight line.
bool RowsAlongLaps(const std::vector<Lap>& laps, const std::vector<float>& c, const std::vector<float>& s, const std::vector<float>& w,
                  double world, std::vector<float>& across, std::vector<float>& sure)
{
    const double metre = TheState().metre;
    const int n = kSize;
    const size_t cells = static_cast<size_t>(n) * n;
    const double texel = world / n;
    const auto Field = [&](double x, double z, double& fx, double& fz) {
        const double u = x / texel - 0.5, v = z / texel - 0.5;
        const int i = std::min(std::max(static_cast<int>(std::floor(u)), 0), n - 2);
        const int j = std::min(std::max(static_cast<int>(std::floor(v)), 0), n - 2);
        const double a = std::min(std::max(u - i, 0.0), 1.0), b = std::min(std::max(v - j, 0.0), 1.0);
        const auto At = [&](const std::vector<float>& f) {
            const size_t k = static_cast<size_t>(j) * n + i;
            return (f[k] * (1 - a) + f[k + 1] * a) * (1 - b) + (f[k + n] * (1 - a) + f[k + n + 1] * a) * b;
        };
        const double cc = At(c), ss = At(s), ww = At(w), m = std::sqrt(cc * cc + ss * ss);
        const double angle = 0.5 * std::atan2(ss, cc);
        fx = std::cos(angle);
        fz = std::sin(angle);
        return ww > 1e-4 ? m / ww * std::min(2.0 * ww, 1.0) : 0.0;
    };
    struct Point {
        double x, z, reach;
    };
    std::vector<std::vector<Point>> lines;
    int straight = 0, traced = 0;
    const auto Trace = [&](double x, double z, double hx, double hz, const Gate& to, double fromReach) {
        const double length = std::sqrt((to.x - x) * (to.x - x) + (to.z - z) * (to.z - z));
        for (const double pull : { 0.08, 0.2, 0.45 }) {
            std::vector<Point> line{ { x, z, fromReach } };
            double px = x, pz = z, ux = hx, uz = hz, travelled = 0, before = 1e18;
            while (travelled <= 3.0 * length + 150.0) {
                double fx = 0, fz = 0;
                const double sureness = Field(px, pz, fx, fz);
                if (fx * ux + fz * uz < 0) {
                    fx = -fx;
                    fz = -fz;
                }
                double tx = to.x - px, tz = to.z - pz;
                const double distance = std::sqrt(tx * tx + tz * tz);
                if (distance < 0.6 * to.reach || (distance < 1.5 * to.reach && distance > before + 0.01)) {
                    line.push_back({ to.x, to.z, to.reach });
                    // (Each point's reach: the gates' either end of it, in between as far along as it is.)
                    for (size_t k = 1; k + 1 < line.size(); ++k) {
                        const double f = static_cast<double>(k) / (line.size() - 1);
                        line[k].reach = fromReach + (to.reach - fromReach) * f;
                    }
                    ++traced;
                    lines.push_back(std::move(line));
                    return;
                }
                before = distance;
                tx /= distance;
                tz /= distance;
                const double toward = pull + 0.9 * std::max(0.0, 1.0 - distance / (2.0 * to.reach));
                double nx = ux + fx * sureness * 1.2 + tx * toward, nz = uz + fz * sureness * 1.2 + tz * toward;
                const double l = std::sqrt(nx * nx + nz * nz);
                ux = nx / l;
                uz = nz / l;
                px += ux * texel;
                pz += uz * texel;
                travelled += texel;
                line.push_back({ px, pz, 0 });
            }
        }
        ++straight;
        lines.push_back({ { x, z, fromReach }, { to.x, to.z, to.reach } });
    };
    for (const Lap& lap : laps) {
    std::vector<std::pair<int, int>> done;
    const auto Leg = [&](int a, int b) {
        if (a == b || std::find(done.begin(), done.end(), std::make_pair(a, b)) != done.end())
            return;
        done.push_back({ a, b });
        const Gate &from = lap.gates[static_cast<size_t>(a)], &to = lap.gates[static_cast<size_t>(b)];
        Trace(from.x, from.z, from.vx, from.vz, to, from.reach);
    };
    if (lap.haveStart && !lap.first.empty()) {
        const Gate& to = lap.gates[static_cast<size_t>(lap.first.front())];
        const double dx = to.x - lap.startX, dz = to.z - lap.startZ, l = std::sqrt(dx * dx + dz * dz);
        if (l > 1e-6)
            Trace(lap.startX, lap.startZ, dx / l, dz / l, to, to.reach);
    }
    for (size_t k = 0; k + 1 < lap.first.size(); ++k)
        Leg(lap.first[k], lap.first[k + 1]);
    for (size_t k = 0; k < lap.normal.size(); ++k)
        Leg(lap.normal[k], lap.normal[(k + 1) % lap.normal.size()]);
    }
    // Smoothed over about 8 m, twice (the trace wanders with every stroke; a track doesn't zig-zag that
    // tightly), its ends where they are: at the gates.
    const size_t radius = static_cast<size_t>(std::max(2.0, std::round(4.0 * metre / texel)));
    for (int pass = 0; pass < 2; ++pass)
    for (std::vector<Point>& line : lines) {
        if (line.size() < 5)
            continue;
        std::vector<Point> smooth = line;
        for (size_t k = 1; k + 1 < line.size(); ++k) {
            const size_t r = std::min<size_t>({ radius, k, line.size() - 1 - k });
            double x = 0, z = 0;
            for (size_t m = k - r; m <= k + r; ++m) {
                x += line[m].x;
                z += line[m].z;
            }
            smooth[k].x = x / (2 * r + 1);
            smooth[k].z = z / (2 * r + 1);
        }
        line.swap(smooth);
    }
    // Each place within a gate's reach of the line: how far to its left (+) or right, from its nearest stretch.
    across.assign(cells, 0.0f);
    sure.assign(cells, 0.0f);
    std::vector<float> nearest(cells, 1e30f);
    for (const std::vector<Point>& line : lines)
        for (size_t k = 0; k + 1 < line.size(); ++k) {
            const Point &a = line[k], &b = line[k + 1];
            const double dx = b.x - a.x, dz = b.z - a.z, length = std::sqrt(dx * dx + dz * dz);
            if (length < 1e-6)
                continue;
            const double ux = dx / length, uz = dz / length, reach = std::max(a.reach, b.reach);
            const int i0 = std::max(0, static_cast<int>((std::min(a.x, b.x) - reach) / texel));
            const int i1 = std::min(n - 1, static_cast<int>((std::max(a.x, b.x) + reach) / texel));
            const int j0 = std::max(0, static_cast<int>((std::min(a.z, b.z) - reach) / texel));
            const int j1 = std::min(n - 1, static_cast<int>((std::max(a.z, b.z) + reach) / texel));
            for (int j = j0; j <= j1; ++j)
                for (int i = i0; i <= i1; ++i) {
                    const double qx = (i + 0.5) * texel - a.x, qz = (j + 0.5) * texel - a.z;
                    const double along = std::min(std::max(qx * ux + qz * uz, 0.0), length);
                    const double ox = qx - ux * along, oz = qz - uz * along, distance = std::sqrt(ox * ox + oz * oz);
                    const double r = a.reach + (b.reach - a.reach) * (along / length);
                    const size_t k2 = static_cast<size_t>(j) * n + i;
                    if (distance > r || distance >= nearest[k2])
                        continue;
                    nearest[k2] = static_cast<float>(distance);
                    across[k2] = static_cast<float>(ux * qz - uz * qx >= 0 ? distance : -distance);
                    const double edge = distance / r;  // (eased out over the reach's last fifth)
                    sure[k2] = static_cast<float>(edge < 0.8 ? 1.0 : std::max(0.0, (1.0 - edge) / 0.2));
                }
        }
    long long laid = 0;
    for (size_t k = 0; k < cells; ++k)
        laid += sure[k] > 0;
    Log("tilled dirt: the main track's line through its gates (%d layout%s; %d stretches along its paint, %d straight): "
        "rows over %.1f%% of the track's square",
        static_cast<int>(laps.size()), laps.size() == 1 ? "" : "s", traced, straight, 100.0 * laid / cells);
    return traced > 0;
}

// The way the track's own paint goes, for following the track (c, s, w as RowsFromDecals' are). Only
// the paint that is the track: of each texture's strokes, those across the middle of a gate (within 40% of
// its reach of its middle) - how many of the gates have some, and how well they go the gate's way. The
// best and those near it (its surface, its ruts); not the grass painted along its edges, or a fill under
// it all, whose strokes go every way and pulled the line into wiggles the track hasn't got.
bool TrackPaintField(const std::string& text, const std::vector<Lap>& laps, double world, std::vector<float>& c,
                     std::vector<float>& s, std::vector<float>& w, std::vector<std::pair<std::string, int>>& paint)
{
    std::unordered_map<size_t, std::string> names;
    const int n = kSize;
    const size_t cells = static_cast<size_t>(n) * n;
    const double texel = world / n;
    struct Stroke {
        double x, z, size, ux, uz;
        size_t tex;
    };
    std::vector<Stroke> strokes;
    {
        double bx = 0, bz = 0, bsize = 0;
        size_t btex = 0;
        bool have = false;
        for (size_t at = 0; at < text.size();) {
            size_t end = text.find('\n', at);
            if (end == std::string::npos)
                end = text.size();
            const std::string line = text.substr(at, end - at);
            at = end + 1;
            double x = 0, z = 0, angle = 0, size = 0, alpha = 0;
            int used = 0;
            if (sscanf_s(line.c_str(), "[%lf %lf] %lf %lf %lf %n", &x, &z, &angle, &size, &alpha, &used) != 5 || used <= 0) {
                have = false;
                continue;
            }
            std::string name = line.substr(static_cast<size_t>(used));
            while (!name.empty() && (name.back() == '\r' || name.back() == ' '))
                name.pop_back();
            const size_t tex = std::hash<std::string>()(name);
            if (!names.count(tex))
                names[tex] = name;
            if (have && tex == btex) {
                const double dx = x - bx, dz = z - bz, step = std::sqrt(dx * dx + dz * dz);
                if (step > 1e-3 && step < 0.8 * bsize)
                    strokes.push_back({ bx, bz, bsize, dx / step, dz / step, tex });
            }
            bx = x;
            bz = z;
            bsize = size;
            btex = tex;
            have = true;
        }
    }
    std::unordered_map<size_t, std::pair<double, double>> agree;  // texture -> (sum of |cos|, count)
    std::unordered_map<size_t, int> covered;                     // texture -> gates it's across the middle of
    int gateCount = 0;
    for (const Lap& lap : laps)
        for (const Gate& g : lap.gates) {
            ++gateCount;
            std::unordered_map<size_t, bool> here;
            for (const Stroke& st : strokes) {
                const double dx = st.x - g.x, dz = st.z - g.z;
                const double along = std::fabs(dx * g.vx + dz * g.vz), side = std::fabs(-dx * g.vz + dz * g.vx);
                if (along > std::max(0.5 * st.size, 6.0) || side > 0.4 * g.reach)
                    continue;
                std::pair<double, double>& a = agree[st.tex];
                a.first += std::fabs(st.ux * g.vx + st.uz * g.vz);
                a.second += 1;
                here[st.tex] = true;
            }
            for (const auto& h : here)
                ++covered[h.first];
        }
    if (gateCount == 0)
        return false;
    std::unordered_map<size_t, double> score;
    double best = 0;
    for (const auto& a : agree) {
        const double sc = a.second.first / a.second.second * covered[a.first] / gateCount;
        score[a.first] = sc;
        best = std::max(best, sc);
    }
    if (best < 0.3)
        return false;
    c.assign(cells, 0.0f);
    s.assign(cells, 0.0f);
    w.assign(cells, 0.0f);
    int kept = 0;
    std::unordered_map<size_t, int> used;
    for (const Stroke& st : strokes)
        ++used[st.tex];
    paint.clear();
    for (const auto& sc : score)
        if (sc.second >= 0.85 * best) {
            ++kept;
            paint.push_back({ names[sc.first], used[sc.first] });
        }
    for (const Stroke& st : strokes) {
        if (score[st.tex] < 0.85 * best)
            continue;
        const float c2 = static_cast<float>(st.ux * st.ux - st.uz * st.uz), s2 = static_cast<float>(2.0 * st.ux * st.uz);
        const double r = 0.5 * st.size;
        const int i0 = std::max(0, static_cast<int>((st.x - r) / texel)), i1 = std::min(n - 1, static_cast<int>((st.x + r) / texel));
        const int j0 = std::max(0, static_cast<int>((st.z - r) / texel)), j1 = std::min(n - 1, static_cast<int>((st.z + r) / texel));
        for (int j = j0; j <= j1; ++j)
            for (int i = i0; i <= i1; ++i) {
                const double qx = (i + 0.5) * texel - st.x, qz = (j + 0.5) * texel - st.z;
                if (qx * qx + qz * qz > r * r)
                    continue;
                const size_t k = static_cast<size_t>(j) * n + i;
                c[k] += c2;
                s[k] += s2;
                w[k] += 1.0f;
            }
    }
    // (Each place: its strokes' way, then smoothed as RowsFromDecals smooths.)
    for (size_t k = 0; k < cells; ++k)
        if (w[k] > 0) {
            c[k] /= w[k];
            s[k] /= w[k];
            w[k] = 1.0f;
        }
    const int radius = std::max(2, static_cast<int>(std::lround(15.0 / texel)));
    const double sigma = radius / 3.0;
    std::vector<float> kernel(static_cast<size_t>(2 * radius + 1)), tmp(cells);
    double total = 0;
    for (int k = -radius; k <= radius; ++k)
        total += kernel[static_cast<size_t>(k + radius)] = static_cast<float>(std::exp(-0.5 * k * k / (sigma * sigma)));
    for (float& k : kernel)
        k = static_cast<float>(k / total);
    for (std::vector<float>* a : { &c, &s, &w })
        for (int pass = 0; pass < 2; ++pass) {
            for (int j = 0; j < n; ++j)
                for (int i = 0; i < n; ++i) {
                    float sum = 0;
                    for (int k = -radius; k <= radius; ++k) {
                        const int ii = pass == 0 ? std::min(std::max(i + k, 0), n - 1) : i;
                        const int jj = pass == 1 ? std::min(std::max(j + k, 0), n - 1) : j;
                        sum += (*a)[static_cast<size_t>(jj) * n + ii] * kernel[static_cast<size_t>(k + radius)];
                    }
                    tmp[static_cast<size_t>(j) * n + i] = sum;
                }
            a->swap(tmp);
        }
    std::string chosen;
    for (const auto& p : paint)
        chosen += (chosen.empty() ? "" : ", ") + p.first;
    Log("tilled dirt: the track's own paint: %d of %d textures (best agrees %.2f with the gates): %s", kept,
        static_cast<int>(score.size()), best, chosen.c_str());
    return true;
}

// The rows from the decals: each place's way (the stroke last laid over it), smoothed a little; then
// across it, how far - grown out from the surest places, each next one's way turned to agree with the
// one it's reached from, and evened out (so a bend's rows bend round it, the same distance apart).
// across: game units; sure: 0..1 (0: no rows there - nothing painted, or the ways there disagree).
void RowsFromDecals(const std::string& text, const std::vector<Lap>& laps, double world, std::vector<float>& across,
                    std::vector<float>& sure, std::vector<std::pair<std::string, int>>& paint)
{
    const int n = kSize;
    const size_t cells = static_cast<size_t>(n) * n;
    const double texel = world / n;
    std::vector<float> way(cells, std::nanf(""));
    struct Decal {
        double x, z, size;
        size_t tex;  // (its texture's name: a hash, to tell strokes of one paint from another's)
    };
    Decal before{ 0, 0, 0, 0 };
    bool haveBefore = false;
    long long strokes = 0;
    for (size_t at = 0; at < text.size();) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos)
            end = text.size();
        const std::string line = text.substr(at, end - at);
        at = end + 1;
        double x = 0, z = 0, angle = 0, size = 0, alpha = 0;
        int used = 0;
        if (sscanf_s(line.c_str(), "[%lf %lf] %lf %lf %lf %n", &x, &z, &angle, &size, &alpha, &used) != 5 || used <= 0) {
            haveBefore = false;
            continue;
        }
        const Decal d{ x, z, size, std::hash<std::string>()(line.substr(static_cast<size_t>(used))) };
        if (haveBefore && d.tex == before.tex) {
            const double dx = d.x - before.x, dz = d.z - before.z, step = std::sqrt(dx * dx + dz * dz);
            if (step > 1e-3 && step < 0.8 * before.size) {
                const float t = static_cast<float>(std::atan2(dz, dx));
                const double r = 0.5 * before.size;
                const int i0 = std::max(0, static_cast<int>((before.x - r) / texel)), i1 = std::min(n - 1, static_cast<int>((before.x + r) / texel));
                const int j0 = std::max(0, static_cast<int>((before.z - r) / texel)), j1 = std::min(n - 1, static_cast<int>((before.z + r) / texel));
                for (int j = j0; j <= j1; ++j)
                    for (int i = i0; i <= i1; ++i) {
                        const double qx = (i + 0.5) * texel - before.x, qz = (j + 0.5) * texel - before.z;
                        if (qx * qx + qz * qz <= r * r)
                            way[static_cast<size_t>(j) * n + i] = t;
                    }
                ++strokes;
            }
        }
        before = d;
        haveBefore = true;
    }
    // Smoothed (a line's way: doubled, so a stroke one way and one back agree), and how much they agree.
    std::vector<float> c(cells, 0.0f), s(cells, 0.0f), w(cells, 0.0f), tmp(cells);
    for (size_t k = 0; k < cells; ++k)
        if (!std::isnan(way[k])) {
            c[k] = std::cos(2.0f * way[k]);
            s[k] = std::sin(2.0f * way[k]);
            w[k] = 1.0f;
        }
    // (Over about a track's half width - 5 m: the way the track goes, not each stroke's wander. A brush
    // dragged back and forth over a bend, or ruts laid across the paint, left the way there all noise.)
    const int radius = std::max(2, static_cast<int>(std::lround(15.0 / texel)));
    const double sigma = radius / 3.0;
    std::vector<float> kernel(static_cast<size_t>(2 * radius + 1));
    double total = 0;
    for (int k = -radius; k <= radius; ++k)
        total += kernel[static_cast<size_t>(k + radius)] = static_cast<float>(std::exp(-0.5 * k * k / (sigma * sigma)));
    for (float& k : kernel)
        k = static_cast<float>(k / total);
    for (std::vector<float>* a : { &c, &s, &w }) {
        for (int pass = 0; pass < 2; ++pass) {
            for (int j = 0; j < n; ++j)
                for (int i = 0; i < n; ++i) {
                    float sum = 0;
                    for (int k = -radius; k <= radius; ++k) {
                        const int ii = pass == 0 ? std::min(std::max(i + k, 0), n - 1) : i;
                        const int jj = pass == 1 ? std::min(std::max(j + k, 0), n - 1) : j;
                        sum += (*a)[static_cast<size_t>(jj) * n + ii] * kernel[static_cast<size_t>(k + radius)];
                    }
                    tmp[static_cast<size_t>(j) * n + i] = sum;
                }
            a->swap(tmp);
        }
    }
    // With its timing gates: the main track's own line (and nowhere else), along its own paint.
    if (!laps.empty()) {
        std::vector<float> tc, ts, tw;
        const bool own = TrackPaintField(text, laps, world, tc, ts, tw, paint);
        if (own ? RowsAlongLaps(laps, tc, ts, tw, world, across, sure) : RowsAlongLaps(laps, c, s, w, world, across, sure))
            return;
    }
    std::vector<float> nx(cells), nz(cells), conf(cells);
    for (size_t k = 0; k < cells; ++k) {
        const float m = std::sqrt(c[k] * c[k] + s[k] * s[k]);
        conf[k] = w[k] > 1e-4f ? m / w[k] * std::min(2.0f * w[k], 1.0f) : 0.0f;
        const float a = 0.5f * std::atan2(s[k], c[k]);
        nx[k] = -std::sin(a);  // across the way
        nz[k] = std::cos(a);
    }
    // Grown out from the surest places.
    constexpr float kLeast = 0.15f;
    std::vector<float> phi(cells, 0.0f);
    std::vector<uint8_t> done(cells, 0);
    std::vector<std::pair<float, int>> seeds;
    for (size_t k = 0; k < cells; ++k)
        if (conf[k] >= kLeast)
            seeds.push_back({ conf[k], static_cast<int>(k) });
    std::sort(seeds.begin(), seeds.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    std::priority_queue<std::pair<float, int>> grow;
    const int di[4] = { 1, -1, 0, 0 }, dj[4] = { 0, 0, 1, -1 };
    for (const auto& seed : seeds) {
        if (done[seed.second])
            continue;
        done[seed.second] = 1;
        grow.push(seed);
        while (!grow.empty()) {
            const int k0 = grow.top().second;
            grow.pop();
            const int i0 = k0 % n, j0 = k0 / n;
            for (int d = 0; d < 4; ++d) {
                const int i1 = i0 + di[d], j1 = j0 + dj[d];
                if (i1 < 0 || j1 < 0 || i1 >= n || j1 >= n)
                    continue;
                const int k1 = j1 * n + i1;
                if (done[k1] || conf[k1] < kLeast)
                    continue;
                if (nx[k1] * nx[k0] + nz[k1] * nz[k0] < 0) {
                    nx[k1] = -nx[k1];
                    nz[k1] = -nz[k1];
                }
                phi[k1] = phi[k0] + 0.5f * (nx[k0] + nx[k1]) * di[d] + 0.5f * (nz[k0] + nz[k1]) * dj[d];
                done[k1] = 1;
                grow.push({ conf[k1], k1 });
            }
        }
    }
    // Evened out - but where two ways it grew meet with distances far apart (round a loop the little
    // errors add up), left a seam, rows meeting rows: evened out, the jump became a steep slope across
    // whole stretches of track, its rows too close together to draw.
    for (int iteration = 0; iteration < 30; ++iteration)
        for (int j = 0; j < n; ++j)
            for (int i = 0; i < n; ++i) {
                const int k = j * n + i;
                if (!done[k])
                    continue;
                float sum = phi[k];
                int count = 1;
                for (int d = 0; d < 4; ++d) {
                    const int i1 = i + di[d], j1 = j + dj[d];
                    if (i1 < 0 || j1 < 0 || i1 >= n || j1 >= n)
                        continue;
                    const int k1 = j1 * n + i1;
                    if (!done[k1] || nx[k1] * nx[k] + nz[k1] * nz[k] < 0.3f)
                        continue;
                    const float estimate = phi[k1] - (0.5f * (nx[k] + nx[k1]) * di[d] + 0.5f * (nz[k] + nz[k1]) * dj[d]);
                    if (std::fabs(estimate - phi[k]) > 1.5f)
                        continue;  // (a seam)
                    sum += estimate;
                    ++count;
                }
                phi[k] = sum / count;
            }
    // (Tests: MXCAM_TEST_TILL_DUMP=file - the way across, how sure, and the distance, raw floats.)
    char dump[MAX_PATH] = "";
    if (GetEnvironmentVariableA("MXCAM_TEST_TILL_DUMP", dump, sizeof dump) > 0) {
        FILE* out = nullptr;
#ifdef _WIN32
        fopen_s(&out, dump, "wb");
#else
        out = fopen(dump, "wb");
#endif
        if (out) {
            fwrite(nx.data(), sizeof(float), cells, out);
            fwrite(nz.data(), sizeof(float), cells, out);
            fwrite(conf.data(), sizeof(float), cells, out);
            fwrite(phi.data(), sizeof(float), cells, out);
            fclose(out);
        }
    }
    across.assign(cells, 0.0f);
    sure.assign(cells, 0.0f);
    long long laid = 0;
    for (size_t k = 0; k < cells; ++k)
        if (done[k]) {
            across[k] = static_cast<float>(phi[k] * texel);
            sure[k] = std::min(1.0f, (conf[k] - kLeast) / 0.35f);
            ++laid;
        }
    Log("tilled dirt: rows from %lld decal strokes over %.1f%% of the track's square", strokes, 100.0 * laid / cells);
}

// ---- The track's own paint's colour ----------------------------------------------------------------
// Its textures (plain PNG or PPM images; anything else is left alone), found as the game finds them: a
// name with '@' is from the game folder (or the personal folder), loose or in a .saf archive.
std::string FindFile(const std::string& wanted)
{
    for (const wchar_t* folder : { paths::GameFolder(), paths::PersonalFolder() }) {
        if (!folder || !folder[0])
            continue;
        std::error_code e;
        const std::filesystem::path loose = std::filesystem::path(folder) / std::filesystem::u8path(wanted);
        if (std::filesystem::is_regular_file(loose, e))
            return ReadSource(Source{ loose }, 64ull << 20);
    }
    for (const wchar_t* folder : { paths::GameFolder(), paths::PersonalFolder() }) {
        if (!folder || !folder[0])
            continue;
        std::error_code error;
        for (const auto& entry : std::filesystem::directory_iterator(std::filesystem::path(folder), error)) {
            std::error_code e;
            std::string ext = entry.path().extension().string();
            for (char& ch : ext)
                ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            if (ext != ".saf" || !entry.is_regular_file(e))
                continue;
            std::ifstream file(entry.path(), std::ios::binary);
            std::string header;
            char buffer[65536];
            size_t end = std::string::npos;
            while (file && end == std::string::npos && header.size() < (16u << 20)) {
                file.read(buffer, sizeof buffer);
                if (file.gcount() <= 0)
                    break;
                header.append(buffer, static_cast<size_t>(file.gcount()));
                const size_t at = header.find("\n-\n");
                if (at != std::string::npos)
                    end = at + 3;
            }
            if (end == std::string::npos)
                continue;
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
                if (line.compare(static_cast<size_t>(after + 1 - line.c_str()), std::string::npos, wanted) == 0)
                    return ReadSource(Source{ entry.path(), offset, size, false }, 64ull << 20);
                offset += size;
            }
        }
    }
    return std::string();
}

double Linear(double v) { return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4); }

// A picture's average colour (linear), weighed by its opacity; false: not a picture that can be read.
bool AverageColour(const std::string& bytes, double rgb[3], double& weight, double* coverage = nullptr)
{
    rgb[0] = rgb[1] = rgb[2] = weight = 0;
    double samples = 0;
    const auto Add = [&](const uint8_t* p, bool alpha) {
        const double a = alpha ? p[3] / 255.0 : 1.0;
        for (int k = 0; k < 3; ++k)
            rgb[k] += Linear(p[k] / 255.0) * a;
        weight += a;
        samples += 1;
    };
    if (bytes.size() > 2 && bytes[0] == 'P' && bytes[1] == '6') {  // PPM
        int w = 0, h = 0, top = 0, used = 0;
        if (sscanf_s(bytes.c_str(), "P6 %d %d %d%n", &w, &h, &top, &used) != 3 || w <= 0 || h <= 0 || top != 255)
            return false;
        const size_t start = static_cast<size_t>(used) + 1, count = static_cast<size_t>(w) * h;
        if (bytes.size() < start + count * 3)
            return false;
        for (size_t k = 0; k < count; k += 7)
            Add(reinterpret_cast<const uint8_t*>(bytes.data()) + start + k * 3, false);
    } else if (bytes.size() > 8 && std::memcmp(bytes.data(), "\x89PNG", 4) == 0) {
#ifdef _WIN32
        static thread_local const HRESULT com = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        (void)com;
        IWICImagingFactory* factory = nullptr;
        IWICStream* stream = nullptr;
        IWICBitmapDecoder* decoder = nullptr;
        IWICBitmapFrameDecode* frame = nullptr;
        IWICBitmapScaler* scaler = nullptr;
        IWICFormatConverter* converter = nullptr;
        HRESULT hr = CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
        if (SUCCEEDED(hr))
            hr = factory->CreateStream(&stream);
        if (SUCCEEDED(hr))
            hr = stream->InitializeFromMemory(reinterpret_cast<BYTE*>(const_cast<char*>(bytes.data())), static_cast<DWORD>(bytes.size()));
        if (SUCCEEDED(hr))
            hr = factory->CreateDecoderFromStream(stream, nullptr, WICDecodeMetadataCacheOnDemand, &decoder);
        if (SUCCEEDED(hr))
            hr = decoder->GetFrame(0, &frame);
        if (SUCCEEDED(hr))
            hr = factory->CreateBitmapScaler(&scaler);
        if (SUCCEEDED(hr))
            hr = scaler->Initialize(frame, 128, 128, WICBitmapInterpolationModeFant);  // (an average: a small copy is plenty)
        if (SUCCEEDED(hr))
            hr = factory->CreateFormatConverter(&converter);
        if (SUCCEEDED(hr))
            hr = converter->Initialize(scaler, GUID_WICPixelFormat32bppRGBA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                       WICBitmapPaletteTypeCustom);
        std::vector<uint8_t> pixels(128 * 128 * 4);
        if (SUCCEEDED(hr))
            hr = converter->CopyPixels(nullptr, 128 * 4, static_cast<UINT>(pixels.size()), pixels.data());
        if (converter) converter->Release();
        if (scaler) scaler->Release();
        if (frame) frame->Release();
        if (decoder) decoder->Release();
        if (stream) stream->Release();
        if (factory) factory->Release();
        if (FAILED(hr))
            return false;
        for (size_t k = 0; k < pixels.size(); k += 4)
            Add(&pixels[k], true);
#else
        int w = 0, h = 0, channels = 0;
        unsigned char* pixels = stbi_load_from_memory(reinterpret_cast<const unsigned char*>(bytes.data()),
                                                      static_cast<int>(bytes.size()), &w, &h, &channels, 4);
        if (!pixels)
            return false;
        for (size_t k = 0; k < static_cast<size_t>(w) * h; k += 7)
            Add(pixels + k * 4, true);
        stbi_image_free(pixels);
#endif
    } else {
        return false;
    }
    if (coverage)
        *coverage = samples > 0 ? weight / samples : 0.0;
    if (weight <= 0)
        return false;
    for (int k = 0; k < 3; ++k)
        rgb[k] /= weight;
    return true;
}

// The yellow of the track's own paint ((g - b) / (r - b), as the shader tells sand by): a supercross
// track's dirt is as yellow as sand is elsewhere, and was left alone as sand. Only a supercross track's
// (its name says so - "sx", "supercross", "arenacross"): on an outdoor track yellow ground stays sand, as
// colour alone can't tell it there (one's dirt is yellower than its own sand). -1: not known, an outdoor
// track, or a sand track (its paint is sand, and sand stays as it is).
double PaintYellow(const std::vector<std::pair<std::string, int>>& paint, const std::string& track,
                   const std::vector<const TrackFiles*>& layouts)
{
    bool supercross = false;
    for (const TrackFiles* t : layouts) {
        std::string name = t->name;
        for (char& ch : name)
            ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (name.find("sand") != std::string::npos) {
            Log("tilled dirt: %s is a sand track: its sand stays sand", t->name.c_str());
            return -1.0;
        }
        if (name.find("sx") != std::string::npos || name.find("supercross") != std::string::npos ||
            name.find("arenacross") != std::string::npos)
            supercross = true;
    }
    if (!supercross)
        return -1.0;
    double sum[3] = {}, total = 0;
    for (const auto& p : paint) {
        std::string wanted = p.first;
        const bool fromGame = !wanted.empty() && wanted[0] == '@';
        if (fromGame)
            wanted.erase(0, 1);
        std::string bytes = FindFile(wanted);
        if (bytes.empty() && !fromGame)
            bytes = FindFile(track + "/" + wanted);
        double rgb[3], weight = 0;
        if (bytes.empty() || !AverageColour(bytes, rgb, weight)) {
            Log("tilled dirt: the track's paint %s: not read", p.first.c_str());
            continue;
        }
        for (int k = 0; k < 3; ++k)
            sum[k] += rgb[k] * p.second;
        total += p.second;
    }
    if (total <= 0)
        return -1.0;
    for (double& v : sum)
        v /= total;
    const double yellow = (sum[1] - sum[2]) / std::max(sum[0] - sum[2], 1e-4);
    Log("tilled dirt: the track's own paint is %.0f %.0f %.0f (linear x 255), its yellow %.2f%s", sum[0] * 255, sum[1] * 255,
        sum[2] * 255, yellow, yellow > 0.43 ? ": ground that colour is this track's dirt, not sand" : "");
    return yellow;
}

// The loaded track's rows from its decals, once a map (the thread; after the heightmap is known).
void LayDecals(State& s)
{
    if (g_decalsFor == s.generation || s.heights != 1 || g_builtFor <= 0)
        return;
    g_decalsFor = s.generation;
    MakeFlat(s, g_builtFor);  // (riding's rows let go on the steep too)
    Catalogue();
    const TrackFiles* track = Identify(g_builtFor, s.heightsWidth, s.heightsLow, s.heightsHigh);
    if (!track) {
        Log("tilled dirt: no track's terrain.hf is this heightmap (%d wide, %.4f..%.4f, %.1f units): rows from riding only",
            static_cast<int>(s.heightsWidth), static_cast<double>(s.heightsLow), static_cast<double>(s.heightsHigh), g_builtFor);
        return;
    }
    if (!track->haveDecals) {
        Log("tilled dirt: the track is %s - it has no decals: rows from riding only", track->name.c_str());
        return;
    }
    Log("tilled dirt: the track is %s: its rows from its decals", track->name.c_str());
    std::vector<float> across, sure;
    // Every layout on this terrain: its line (the same gates twice: once).
    std::vector<Lap> laps;
    std::vector<std::string> seenGates;
    for (const TrackFiles* layout : IdentifyAll(g_builtFor, s.heightsWidth, s.heightsLow, s.heightsHigh)) {
        if (!layout->haveGates)
            continue;
        std::string text = ReadSource(layout->gates);
        if (std::find(seenGates.begin(), seenGates.end(), text) != seenGates.end())
            continue;
        Lap lap;
        if (ParseLap(text, lap)) {
            laps.push_back(std::move(lap));
            seenGates.push_back(std::move(text));
        }
    }
    std::vector<std::pair<std::string, int>> paint;
    RowsFromDecals(ReadSource(track->decals), laps, g_builtFor, across, sure, paint);
    s.paintYellow = PaintYellow(paint, track->name, IdentifyAll(g_builtFor, s.heightsWidth, s.heightsLow, s.heightsHigh));
    const unsigned generation = s.generation;
    const std::lock_guard<std::mutex> hold(s.lock);
    if (s.generation != generation || s.across.size() != across.size())
        return;  // (another track meanwhile)
    g_laidTrack = track->name;
    for (size_t k = 0; k < across.size(); ++k)
        if (sure[k] > 0) {
            s.across[k] = across[k];
            s.sure[k] = static_cast<uint8_t>(std::lround(255.0f * sure[k] * FlatAt(k)));  // (none on the steep)
            s.who[k] = kDecals;
        }
    for (uint8_t& d : s.dirty)
        d = 1;
    s.dirtyCount = static_cast<int>(s.dirty.size());
}

// One stretch of a rider's line, a to b (world x, z): every texel in reach that's nobody's yet takes it,
// and those that are this pass's own take whichever of its stretches is nearest (so round a bend the
// distance is to the bend, not to a straight line through it).
void Lay(State& s, int rider, double ax, double az, double bx, double bz, double t)
{
    const double texel = s.texel, reach = kReach * s.metre;
    const double dx = bx - ax, dz = bz - az, length = std::sqrt(dx * dx + dz * dz);
    if (texel <= 0 || length <= 1e-6)
        return;
    const double ux = dx / length, uz = dz / length;
    const int x0 = std::max(0, static_cast<int>(std::floor((std::min(ax, bx) - reach) / texel - 0.5)));
    const int x1 = std::min(kSize - 1, static_cast<int>(std::ceil((std::max(ax, bx) + reach) / texel - 0.5)));
    const int z0 = std::max(0, static_cast<int>(std::floor((std::min(az, bz) - reach) / texel - 0.5)));
    const int z1 = std::min(kSize - 1, static_cast<int>(std::ceil((std::max(az, bz) + reach) / texel - 0.5)));
    if (x0 > x1 || z0 > z1)
        return;
    const float now = static_cast<float>(t);
    for (int j = z0; j <= z1; ++j) {
        const double qz = (j + 0.5) * texel - az;
        for (int i = x0; i <= x1; ++i) {
            const double qx = (i + 0.5) * texel - ax;
            const double along = std::min(std::max(qx * ux + qz * uz, 0.0), length);
            const double ox = qx - ux * along, oz = qz - uz * along;
            const double distance = std::sqrt(ox * ox + oz * oz);
            if (distance > reach)
                continue;
            const size_t k = static_cast<size_t>(j) * kSize + i;
            const int owner = s.who[k];
            if (owner != 0 && (owner != rider || std::fabs(s.when[k] - now) > kSamePass || distance >= std::fabs(s.across[k])))
                continue;
            // Left of the way it went (+), or right (-).
            const double side = ux * qz - uz * qx;
            s.across[k] = static_cast<float>(side >= 0 ? distance : -distance);
            const double edge = distance / reach;  // (eased out over its last quarter)
            const double ease = edge < 0.75 ? 1.0 : std::max(0.0, 1.0 - (edge - 0.75) / 0.25);
            s.sure[k] = static_cast<uint8_t>(std::lround(255.0 * ease * ease * (3.0 - 2.0 * ease) * FlatAt(k)));
            s.who[k] = rider;
            s.when[k] = now;
            uint8_t& d = s.dirty[static_cast<size_t>(j / kTile) * kTiles + i / kTile];
            if (!d) {
                d = 1;
                ++s.dirtyCount;
            }
        }
    }
    ++s.segments;
}

// What came in, laid down (the thread; or a test).
void Pump()
{
    State& s = TheState();
    std::vector<Sample> in;
    {
        const std::lock_guard<std::mutex> hold(s.lock);
        in.swap(s.queue);
    }
    const double world = s.world;
    if (s.forget.exchange(false) || (world > 0 && std::fabs(world - g_builtFor) > 1e-6 * world))
        g_pending = true;
    // Another track, or the same one again (a rejoin, a restart: the game builds its terrain anew): the
    // map is kept, rows and all, until it's known which - the same track's stays as it is (cleared and
    // sent up again, its rows came back a piece at a time).
    if (g_pending) {
        in.clear();
        if (world <= 0) {
            const std::lock_guard<std::mutex> hold(s.lock);
            g_builtFor = 0;
            s.texelNow = 0.0;
            g_laidTrack.clear();
            g_pending = false;
            return;
        }
        if (s.heights == 0 && TestWorld() <= 0)
            return;  // (the heightmap's to be read yet)
        const TrackFiles* same = nullptr;
        if (s.heights == 1 && !g_laidTrack.empty() && std::fabs(world - g_builtFor) <= 1e-6 * world) {
            Catalogue();
            same = Identify(world, s.heightsWidth, s.heightsLow, s.heightsHigh);
            if (same && same->name != g_laidTrack)
                same = nullptr;
        }
        g_pending = false;
        if (same) {
            Log("tilled dirt: the same track again (%s): its rows kept", g_laidTrack.c_str());
        } else {
            const std::lock_guard<std::mutex> hold(s.lock);
            Build(s, world);
            g_laidTrack.clear();
        }
    }
    if (g_builtFor <= 0)
        return;
    LayDecals(s);
    if (!g_laidTrack.empty()) {
        s.samples += static_cast<long long>(in.size());
        return;  // (the track's own rows: riding doesn't change them - it made them shift under you)
    }
    const double metre = s.metre, step = kStep * metre, jump = kJump * metre;
    for (const Sample& p : in) {
        if (p.x < 0 || p.z < 0 || p.x > world || p.z > world)
            continue;
        Last& last = g_last[p.rider];
        const double dx = p.x - last.x, dz = p.z - last.z, d2 = dx * dx + dz * dz;
        if (p.t - last.t > kGap || p.t < last.t || d2 > jump * jump) {
            last = Last{ p.x, p.z, p.t };  // (a path starts here)
            continue;
        }
        if (d2 < step * step)
            continue;  // (not moved on: the next point is from where it was)
        {
            // (Held a stretch at a time - some microseconds: the game's thread never waits on it, see TakeTiles.)
            const std::lock_guard<std::mutex> hold(s.lock);
            Lay(s, p.rider, last.x, last.z, p.x, p.z, p.t);
        }
        last = Last{ p.x, p.z, p.t };
    }
    s.samples += static_cast<long long>(in.size());
}

void Work()
{
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_LOWEST);
#endif
    State& s = TheState();
    while (s.on) {
        Pump();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    s.running = false;
}

void Push(const Sample& p, bool wait)
{
    State& s = TheState();
    std::unique_lock<std::mutex> hold(s.lock, std::defer_lock);
    if (wait)
        hold.lock();
    else if (!hold.try_lock())
        return;  // (the game's thread: a point missed now and then is nothing)
    if (s.queue.size() < 200000)
        s.queue.push_back(p);
}

}  // namespace

// (For tests: MXCAM_TEST_TILL_WORLD - the track this wide, the world's middle in its middle.)
static double TestWorld()
{
    static const double size = [] {
        char text[32] = "";
        return GetEnvironmentVariableA("MXCAM_TEST_TILL_WORLD", text, sizeof text) > 0 ? std::atof(text) : 0.0;
    }();
    return size;
}

void Frame(bool on, const double* own, double now, double metre)
{
    State& s = TheState();
    if (TestWorld() > 0)
        s.world = TestWorld();
    if (!on) {
        s.on = false;
        return;
    }
    if (metre > 0)
        s.metre = metre;
    s.on = true;
    if (!s.running) {
        s.running = true;
        std::thread(Work).detach();
    }
    // (Your position at ten a second is plenty: the line is laid a metre and a half at a time.)
    static double sentAt = -1e9;
    if (own && now - sentAt >= 0.1) {
        sentAt = now;
        Push(Sample{ kOwn, own[0] + Offset(), own[2] + Offset(), now }, false);
    }
    // (Tests: MXCAM_TEST_TILL_CIRCLE="x,z,radius" (world, game units): another rider going round that circle
    // at 10 m/s, as the recording would tell of one.)
    static double circle[3] = { 0, 0, -1 };
    if (circle[2] < 0) {
        circle[2] = 0;
        char text[96] = "";
        if (GetEnvironmentVariableA("MXCAM_TEST_TILL_CIRCLE", text, sizeof text) > 0)
            sscanf_s(text, "%lf,%lf,%lf", &circle[0], &circle[1], &circle[2]);
    }
    static double circleAt = -1e9;
    if (circle[2] > 0 && now - circleAt >= 0.125) {
        circleAt = now;
        const double angle = now * 10.0 * s.metre / circle[2];
        Recorded(99, circle[0] + circle[2] * std::cos(angle), circle[1] + circle[2] * std::sin(angle), now);
    }
    // (Tests: MXCAM_TEST_TILL_LINE="x0,z0,x1,z1" (world, game units): another rider down that line, all of it
    // told every half second, as the recording would tell of one riding it over and over.)
    static double line[5] = { 0, 0, 0, 0, -1 };
    if (line[4] < 0) {
        line[4] = 0;
        char text[128] = "";
        if (GetEnvironmentVariableA("MXCAM_TEST_TILL_LINE", text, sizeof text) > 0 &&
            sscanf_s(text, "%lf,%lf,%lf,%lf", &line[0], &line[1], &line[2], &line[3]) == 4)
            line[4] = 1;
    }
    static double lineAt = -1e9;
    if (line[4] > 0 && now - lineAt >= 0.5) {
        lineAt = now;
        const double length = std::hypot(line[2] - line[0], line[3] - line[1]);
        const int steps = std::max(1, static_cast<int>(length / s.metre));
        for (int k = 0; k <= steps; ++k) {
            const double f = static_cast<double>(k) / steps;
            Recorded(98, line[0] + (line[2] - line[0]) * f, line[1] + (line[3] - line[1]) * f, now + 0.1 * f);
        }
    }
    // (Tests: what's learnt, written every second as F11 writes it.)
    static double reportedAt = now;
    if (TestWorld() > 0 && now - reportedAt > 1.0) {
        reportedAt = now;
        Report();
    }
}

void SetWorldSize(double size)
{
    if (TestWorld() <= 0)
        TheState().world = size;
}

double Offset() { return 0.5 * TestWorld(); }

void NewTrack()
{
    State& s = TheState();
    s.forget = true;
    s.heights = 0;
    const std::lock_guard<std::mutex> hold(s.lock);
    s.queue.clear();
}

void Recorded(int rider, double x, double z, double t)
{
    if (rider != 0 && TheState().on)
        Push(Sample{ rider, x + Offset(), z + Offset(), t }, true);
}

double Texel() { return TheState().texelNow; }

bool WantsHeights()
{
    const State& s = TheState();
    return s.on && s.heights == 0 && TestWorld() <= 0;
}

void SetHeightField(std::vector<float> heights, int width, int height)
{
    State& s = TheState();
    const std::lock_guard<std::mutex> hold(s.lock);
    s.field = std::move(heights);
    s.fieldW = width;
    s.fieldH = height;
}

void SetHeights(int width, double low, double high)
{
    State& s = TheState();
    s.heightsWidth = width;
    s.heightsLow = low;
    s.heightsHigh = high;
    s.heights = width > 0 ? 1 : 2;
}

unsigned Generation() { return TheState().generation; }

std::string ReadGameFile(const std::string& name) { return FindFile(name); }

bool PictureColour(const std::string& bytes, double rgb[3], double& coverage)
{
    double weight = 0;
    return AverageColour(bytes, rgb, weight, &coverage);
}

double PaintYellow()
{
    // (Tests: MXCAM_TEST_PAINT_YELLOW - a supercross track's paint this yellow.)
    static const double test = [] {
        char text[32] = "";
        return GetEnvironmentVariableA("MXCAM_TEST_PAINT_YELLOW", text, sizeof text) > 0 ? std::atof(text) : -2.0;
    }();
    return test > -2.0 ? test : TheState().paintYellow.load();
}

int TakeTiles(int max, std::vector<Tile>& out)
{
    State& s = TheState();
    std::unique_lock<std::mutex> hold(s.lock, std::try_to_lock);
    if (!hold.owns_lock())
        return 0;  // (the thread has it: next frame)
    int taken = 0;
    if (s.dirtyCount <= 0 || s.dirty.empty())
        return 0;
    for (int t = 0; t < kTiles * kTiles && taken < max && s.dirtyCount > 0; ++t) {
        if (!s.dirty[t])
            continue;
        s.dirty[t] = 0;
        --s.dirtyCount;
        if (static_cast<int>(out.size()) <= taken)
            out.emplace_back();
        Tile& tile = out[taken++];
        tile.x = (t % kTiles) * kTile;
        tile.y = (t / kTiles) * kTile;
        tile.texels.resize(static_cast<size_t>(kTile) * kTile * 2);
        float* to = tile.texels.data();
        for (int j = 0; j < kTile; ++j) {
            const size_t row = static_cast<size_t>(tile.y + j) * kSize + tile.x;
            for (int i = 0; i < kTile; ++i) {
                *to++ = s.across[row + i];
                *to++ = s.sure[row + i] / 255.0f;
            }
        }
    }
    return taken;
}

void Report()
{
    State& s = TheState();
    const std::lock_guard<std::mutex> hold(s.lock);
    if (g_builtFor <= 0 || s.who.empty()) {
        Log("tilled dirt: nothing learnt (%s)", s.world > 0 ? "no riding seen yet" : "no track known yet");
        return;
    }
    size_t learnt = 0;
    std::unordered_map<int, size_t> lines;
    for (size_t k = 0; k < s.who.size(); ++k) {
        if (s.who[k]) {
            ++learnt;
            ++lines[s.who[k]];
        }
    }
    Log("tilled dirt: %zu texels of %d learnt (%.1f%% of the track's square, %.0f m^2), from %zu riders' lines "
        "(yours: %zu texels); %lld stretches from %lld points; texel %.2f units",
        learnt, kSize * kSize, 100.0 * learnt / (static_cast<double>(kSize) * kSize),
        learnt * s.texel * s.texel / (s.metre * s.metre), lines.size(), lines.count(kOwn) ? lines[kOwn] : 0,
        static_cast<long long>(s.segments), static_cast<long long>(s.samples), s.texel);
    const auto yours = g_last.find(kOwn);
    if (yours != g_last.end())
        Log("tilled dirt: your line's last point %.1f %.1f (map texel %.0f %.0f)", yours->second.x, yours->second.z,
            yours->second.x / s.texel, yours->second.z / s.texel);
    // The picture: each learnt texel's row (light and dark bands, two to a row's width), its line's own
    // colour tinting it; nobody's: black. North (z = 0) at the top.
    const std::wstring where = std::wstring(paths::DataFolder()) + L"MXS_REMASTERED_tilled.bmp";
    FILE* out = nullptr;
    if (_wfopen_s(&out, where.c_str(), L"wb") != 0 || !out)
        return;
    const int n = kSize;
    const uint32_t rowBytes = n * 3, size = 54 + rowBytes * n;
    uint8_t header[54] = { 'B', 'M' };
    const auto Put = [&](int at, uint32_t v) { std::memcpy(header + at, &v, 4); };
    Put(2, size);
    Put(10, 54);
    Put(14, 40);
    Put(18, n);
    Put(22, static_cast<uint32_t>(-n));  // (top-down)
    header[26] = 1;
    header[28] = 24;
    Put(34, rowBytes * n);
    fwrite(header, 1, 54, out);
    std::vector<uint8_t> row(rowBytes);
    const double period = 4.0 * s.texel;  // (bands four texels apart: the rows themselves are finer than the picture)
    for (int j = 0; j < n; ++j) {
        for (int i = 0; i < n; ++i) {
            const size_t k = static_cast<size_t>(j) * n + i;
            uint8_t* px = &row[static_cast<size_t>(i) * 3];
            if (!s.who[k]) {
                px[0] = px[1] = px[2] = 0;
                continue;
            }
            const double band = 0.5 + 0.5 * std::cos(6.283185307179586 * s.across[k] / period);
            const unsigned h = static_cast<unsigned>(s.who[k]) * 2654435761u;
            const double sure = s.sure[k] / 255.0;
            for (int c = 0; c < 3; ++c)
                px[c] = static_cast<uint8_t>((60 + 150 * band) * sure * (0.6 + 0.4 * ((h >> (8 * c)) & 255) / 255.0));
        }
        fwrite(row.data(), 1, row.size(), out);
    }
    fclose(out);
    Log("tilled dirt: F11 picture written to MXS_REMASTERED_tilled.bmp");
}

void TestPump() { Pump(); }

}  // namespace tilled
}  // namespace mxcam
