// stadiumlights.h
//   Stadium lights (Config::stadiumLights): the light towers and roof lights of a track that has them,
//   lit up. A track makes its lights' glow with billboards - flat pictures that always face the camera -
//   of a soft white (or coloured) glow, named "flare" (2025OMCN's poles: four to a pole; a supercross
//   stadium's roof: dozens). The game draws those faintly, and nothing they shine on is lit. Their places
//   come from the track's own billboards file (loose or in a .saf archive), once the loaded track is known
//   by its heightmap (as tilled dirt knows it): each one's middle is the ground's height there, plus the
//   billboard's own height (a billboard stands on the ground, its y its foot's offset), plus half its size.
//   postfx draws a bright glow at each (bloomed) and lights the ground, bikes and riders around them.
//
//   All of the files' reading is on a thread of its own, once a track: the game's thread only hands over
//   the heightmap (when WantsHeights says so) and takes the lamps when they change.
#pragma once

#include <string>
#include <vector>

namespace mxcam {
namespace stadiumlights {

// One of a track's light flares: its middle (world, game units), its billboard's size (game units: a pole's
// floodlight's ~150), the ground's height under it, and its colour (linear, brightest channel 1).
struct Lamp {
    float x = 0, y = 0, z = 0;
    float size   = 0;
    float ground = 0;
    float r = 1, g = 1, b = 1;
};

// Once a frame on the game's thread: whether the setting is on (off: nothing is read; what's known is kept).
void Frame(bool on);

// Another track (or the same one loaded again): the lamps are forgotten until it's known.
void NewTrack();

// Which track is loaded: the game's heightmap, wanted once a track while the setting is on (the game's
// thread reads it from the terrain's texture when this says so; tilled dirt's the same). world: the map's
// width (game units). width 0: none to be had.
bool WantsHeights();
void SetHeights(std::vector<float> field, int width, int height, double low, double high, double world);

// The loaded track's lamps. version counts up each time they change (0: none known yet); out is only
// written when it differs from the one passed in.
bool Lamps(std::vector<Lamp>& out, unsigned& version);

// F11: what's known (the track, its lamps) into the log.
void Report();

}  // namespace stadiumlights
}  // namespace mxcam
