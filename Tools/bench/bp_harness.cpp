// Standalone harness for NoteForge's basic-pitch port (Source/dsp/BasicPitch.cpp), used by
// validate_basic_pitch.py, which builds it. No JUCE.
//
//   bp_harness model in.f32 out.f32          mono float32 at 22050 Hz -> frames, note, onset, contour (float32)
//   bp_harness notes in.f32 rate             mono float32 at `rate` -> basic-pitch note events, one per line:
//                                            start_frame end_frame pitch amplitude | bend bend ...
//   bp_harness resample in.f32 rate out.f32  resampled to 22050 Hz
#include "dsp/BasicPitch.h"
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

namespace bp = nf::basicpitch;

static std::vector<float> load (const char* path)
{
    std::ifstream f (path, std::ios::binary | std::ios::ate);
    const auto bytes = (size_t) f.tellg();
    std::vector<float> x (bytes / 4);
    f.seekg (0);
    f.read (reinterpret_cast<char*> (x.data()), (std::streamsize) (x.size() * 4));
    return x;
}

static void save (const char* path, const std::vector<float>& v)
{
    std::ofstream f (path, std::ios::binary);
    f.write (reinterpret_cast<const char*> (v.data()), (std::streamsize) (v.size() * 4));
}

int main (int argc, char** argv)
{
    if (argc < 4) { std::fprintf (stderr, "usage: bp_harness model|notes|resample in.f32 ...\n"); return 1; }
    const auto x = load (argv[2]);
    const auto t0 = std::chrono::steady_clock::now();
    if (std::strcmp (argv[1], "model") == 0)
    {
        bp::Posteriors p;
        bp::runModel (x.data(), (int) x.size(), p);
        std::vector<float> out { (float) p.frames };
        out.insert (out.end(), p.note.begin(), p.note.end());
        out.insert (out.end(), p.onset.begin(), p.onset.end());
        out.insert (out.end(), p.contour.begin(), p.contour.end());
        save (argv[3], out);
    }
    else if (std::strcmp (argv[1], "notes") == 0)
    {
        const double rate = std::atof (argv[3]);
        const auto y = bp::resample (x.data(), (int) x.size(), rate, bp::kSampleRate);
        bp::Posteriors p;
        bp::runModel (y.data(), (int) y.size(), p);
        for (const auto& e : bp::createNotes (p))
        {
            std::printf ("%d %d %d %.6f |", e.start, e.end, e.pitch, (double) e.amplitude);
            for (float b : bp::pitchBends (p, e))
                std::printf (" %d", (int) b);
            std::printf ("\n");
        }
    }
    else if (std::strcmp (argv[1], "resample") == 0 && argc >= 5)
    {
        save (argv[4], bp::resample (x.data(), (int) x.size(), std::atof (argv[3]), bp::kSampleRate));
    }
    const auto t1 = std::chrono::steady_clock::now();
    std::fprintf (stderr, "%.3f s\n", std::chrono::duration<double> (t1 - t0).count());
}
