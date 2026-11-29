// standings_replay.cpp
//   A real race through the standings (standings.cpp), offline: a track's timing_gates text (as the lap
//   timer reads it) and every rider's states out of a game recording (samples.csv: slot,x,z,t,recorded
//   tick; riders.txt: number<TAB>name<TAB>bike per line - from a recording by a script). Fed in recorded
//   order, 40 ms at a time as the recording's thread does; the board printed every 20 s of the race and
//   at the end.
//
//   Build: cl /EHsc /std:c++17 tests\standings_replay.cpp src\standings.cpp src\laptimer.cpp src\log.cpp
//          src\paths.cpp shell32.lib ole32.lib
//   Run:   standings_replay <folder with timing_gates.txt, samples.csv, riders.txt> <track name>

#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <vector>

#include "../src/laptimer.h"
#include "../src/standings.h"

using namespace mxcam;

int main(int argc, char** argv)
{
    if (argc < 3) {
        printf("usage: standings_replay <folder> <track>\n");
        return 2;
    }
    const std::string folder = argv[1], track = argv[2];
    std::ifstream g(folder + "/timing_gates.txt", std::ios::binary);
    const std::string gatesText((std::istreambuf_iterator<char>(g)), std::istreambuf_iterator<char>());
    const char* names[1] = { track.c_str() };
    const char* texts[1] = { gatesText.c_str() };
    laptimer::UseTracksForTest(names, texts, 1);
    laptimer::SetTrackName(track);
    const double nowhere[3] = { 0, 0, 0 };
    laptimer::Update(0.0, false, nowhere);
    std::vector<double> gates;
    std::vector<int> first, normal;
    if (!laptimer::CourseOf(gates, first, normal)) {
        printf("the track's gates weren't taken\n");
        return 1;
    }
    printf("%zu gates; first lap %zu, later laps %zu\n", gates.size() / 4, first.size(), normal.size());

    std::vector<std::string> numbers, riders, bikes;
    std::ifstream r(folder + "/riders.txt");
    for (std::string line; std::getline(r, line);) {
        std::istringstream in(line);
        std::string number, name, bike;
        std::getline(in, number, '\t');
        std::getline(in, name, '\t');
        std::getline(in, bike, '\t');
        numbers.push_back(number);
        riders.push_back(name);
        bikes.push_back(bike);
    }
    standings::TestReset();
    standings::NewRace(1, numbers, riders, bikes, -1, 0);
    standings::SetCourse(laptimer::CourseId(), gates, first, normal);

    std::ifstream s(folder + "/samples.csv");
    std::vector<standings::Sample> batch;
    double batchStart = -1, nextPrint = -1;
    const auto Print = [&](double t) {
        standings::Board b;
        unsigned version = 0;
        const bool have = standings::Current(b, version);
        printf("\nrace clock %.0f s: %s, lap %d, %zu on the board\n", t, have ? "a board" : "no board", b.lap, b.rows.size());
        for (size_t i = 0; i < b.rows.size(); ++i)
            printf("  %2zu. #%-4s %-34s %s%.3f%s\n", i + 1, b.rows[i].number.c_str(), b.rows[i].name.substr(0, 34).c_str(), i ? "-" : " ",
                   b.rows[i].gap, b.rows[i].lapsDown ? " (laps down)" : "");
    };
    for (std::string line; std::getline(s, line);) {
        int slot = 0;
        double x = 0, z = 0, t = 0, recorded = 0;
        if (sscanf(line.c_str(), "%d,%lf,%lf,%lf,%lf", &slot, &x, &z, &t, &recorded) != 5)
            continue;
        const double at = recorded / 128.0;
        if (batchStart < 0)
            batchStart = nextPrint = at;
        if (at - batchStart >= 0.04) {
            standings::Feed(1, batch);
            batch.clear();
            batchStart = at;
        }
        if (at >= nextPrint) {
            Print(at);
            nextPrint = at + 20.0;
        }
        batch.push_back(standings::Sample{ slot, static_cast<float>(x), static_cast<float>(z), t });
    }
    standings::Feed(1, batch);
    Print(batchStart);
    return 0;
}
