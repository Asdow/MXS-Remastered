// tilled.h
//   Tilled dirt (Config::tilledDirt): the track's dirt worked into rows that follow the track. Nothing in a
//   track's files says which way it runs, so it's learnt from riding: your own bike, and everyone in the
//   game's recording (gamertags reads it). Each place on the track takes the line of the first rider to go
//   by it, and keeps how far to the left or right of that line it is (game units): the rows are those
//   distances' whole steps, so they run beside the line as it bends. A map of that over the whole track
//   (kSize texels to a side) is filled on a thread of its own at the lowest priority; the game's thread
//   only hands it your position and uploads the parts that changed (a few small tiles a frame).
#pragma once

#include <cstdio>
#include <string>
#include <vector>

namespace mxcam {
namespace tilled {

constexpr int kSize = 1024;  // the map's texels to a side, over the whole track
constexpr int kTile = 32;    // uploaded this many texels square at a time

// Once a frame on the game's thread while the setting is on (on false: the learning stops, what's learnt
// is kept for the track). own: your position in the world (game units), null when not known. now: seconds.
// metre: game units in a metre.
void Frame(bool on, const double* own, double now, double metre);

// The loaded track's width (game units, 0 unknown): the map covers it. Another width: another track.
void SetWorldSize(double size);
// Another track (or the same one loaded again): what's learnt is forgotten.
void NewTrack();

// Which track is loaded: tilled dirt wants the game's heightmap's width (texels) and its lowest and highest
// point, once a track (the game's thread reads them from its heightmap texture, when this says so). Its
// rows are then laid at once from the track's own decals (the brush strokes it's painted with).
bool WantsHeights();
void SetHeights(int width, double low, double high);  // (width 0: none to be had)
// The heights themselves (world units; row j, column i: x = i, z = j heightmap texels - as the game's terrain
// shader reads them), handed over before SetHeights: the rows let go where the ground is steep (berms, jump
// faces), as a track's crew tills only the flat of the track.
void SetHeightField(std::vector<float> heights, int width, int height);

// A rider in the game's recording (gamertags' thread): rider is any number that's the same for the same
// rider in the same recording (0 never); x and z in the world (game units); t its time (seconds, its own
// clock).
void Recorded(int rider, double x, double z, double t);

// The map's texel (game units a side; 0: no track known yet) and how many times it was started over
// (when it changes, the texture is cleared before any tiles go up).
double Texel();
// Where the world's corner is in the map (game units): 0 but in tests.
double Offset();
unsigned Generation();

// The yellow ((g - b) / (r - b), linear) of the loaded track's own paint, its surface's decals: ground that
// colour is the track's dirt, however yellow (a supercross track's is as yellow as sand). -1: not known, or a
// sand track.
double PaintYellow();

// Up to max tiles changed since they were last taken: each one's corner (texels) and its kTile x kTile
// texels, row by row, two floats each (across, how surely) - the game's thread, as it uploads them.
struct Tile {
    int                x, y;
    std::vector<float> texels;
};
int TakeTiles(int max, std::vector<Tile>& out);

// A file as the game finds it (thread-safe; slow - it may look through every .saf archive): name without
// the '@' ("2025OMCN/flare/flare.png"), from the game folder or the personal folder, loose or in a .saf
// archive. Empty: not found.
std::string ReadGameFile(const std::string& name);
// A PNG's or PPM's average colour (linear 0..1, weighed by its opacity) and how much of it is opaque (0..1,
// its mean alpha). False: not a picture that can be read.
bool PictureColour(const std::string& bytes, double rgb[3], double& coverage);

// F11: how much of the track is learnt, and a picture of the rows (MXS_REMASTERED_tilled.bmp).
void Report();

// For tests: the work the thread does, done now.
void TestPump();

}  // namespace tilled
}  // namespace mxcam
