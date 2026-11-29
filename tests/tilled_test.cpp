// tilled_test.cpp
//   Tilled dirt's rows from real tracks' decals (src/tilled.cpp): each track named is found among the
//   game folder's tracks by its own terrain.hf (as the game's heightmap would be), its rows laid, and the
//   picture F11 writes saved as <out>\<track>.bmp, with the time it took.
//     tilled_test.exe <game folder> <out folder> <track> [<track> ...]
#define NOMINMAX
#include <chrono>
#include <cstdarg>
#include <cstdio>
#include <string>

#include "../src/tilled.cpp"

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
std::wstring g_gameFolder, g_outFolder;
const wchar_t* GameFolder() { return g_gameFolder.c_str(); }
const wchar_t* PersonalFolder() { return L""; }
const wchar_t* DataFolder() { return g_outFolder.c_str(); }
}  // namespace paths
}  // namespace mxcam

int main(int argc, char** argv)
{
    using namespace mxcam;
    if (argc < 4) {
        printf("usage: tilled_test <game folder> <out folder> <track> ...\n");
        return 1;
    }
    const auto Wide = [](const char* s) { return std::filesystem::path(s).wstring() + L"\\"; };
    paths::g_gameFolder = Wide(argv[1]);
    paths::g_outFolder = Wide(argv[2]);
    int failed = 0;
    for (int a = 3; a < argc; ++a) {
        // (Its terrain.hf: loose, or the catalogue's - a track in a .saf archive.)
        tilled::Catalogue();
        std::string hf;
        for (const tilled::TrackFiles& t : tilled::g_catalogue)
            if (t.name == argv[a])
                hf = t.hf;
        int n = 0;
        double spacing = 0, low = 0, high = 0;
        if (sscanf_s(hf.c_str(), "%d %lf %lf %lf", &n, &spacing, &low, &high) != 4) {
            printf("%s: no terrain.hf\n", argv[a]);
            ++failed;
            continue;
        }
        const double world = spacing * (2 << n);
        printf("%s: %.1f units across\n", argv[a], world);
        const auto start = std::chrono::steady_clock::now();
        tilled::SetWorldSize(world);
        tilled::NewTrack();
        tilled::SetHeights((2 << n) + 1, low, high);
        tilled::TestPump();
        const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        printf("    %.2f s\n", seconds);
        tilled::Report();
        const std::filesystem::path from = std::filesystem::path(argv[2]) / "MXS_REMASTERED_tilled.bmp";
        std::error_code e;
        std::filesystem::rename(from, std::filesystem::path(argv[2]) / (std::string(argv[a]) + ".bmp"), e);
    }
    return failed;
}
