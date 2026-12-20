// Runs NoteForge's polyphonic detector on a mono float32 raw file (44.1 kHz) and prints the notes shown at a
// sensitivity, one per line: start_s end_s midi peak_level confidence. Options: "sens=X" (the editor's detection
// sensitivity, 0..1, default 0.5), "classic" (the classical detector instead of basic-pitch), "dense" (its
// Dense-chords mode), "psens=X" (its internal sensitivity). Analysis time on stderr.
#include "dsp/Poly.h"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <vector>

int main (int argc, char** argv)
{
    if (argc < 2) { std::fprintf (stderr, "usage: nf_detect file.f32 [dense]\n"); return 1; }
    std::ifstream f (argv[1], std::ios::binary | std::ios::ate);
    const auto bytes = (size_t) f.tellg();
    std::vector<float> x (bytes / 4);
    f.seekg (0);
    f.read (reinterpret_cast<char*> (x.data()), (std::streamsize) (x.size() * 4));
    nf::PolySettings ps;
    float sens = nf::kPolyDefaultSensitivity;
    for (int i = 2; i < argc; ++i)
    {
        if (std::strcmp (argv[i], "dense") == 0) ps.denseChords = true;
        if (std::strcmp (argv[i], "classic") == 0) ps.useModel = false;
        if (std::strncmp (argv[i], "psens=", 6) == 0) ps.sensitivity = (float) std::atof (argv[i] + 6);
        if (std::strncmp (argv[i], "sens=", 5) == 0) sens = (float) std::atof (argv[i] + 5);
    }
    const auto t0 = std::chrono::steady_clock::now();
    const auto r = nf::analyzePolyphonic (x.data(), (int) x.size(), 44100.0, nullptr, nullptr, ps);
    const auto t1 = std::chrono::steady_clock::now();
    std::fprintf (stderr, "analysis %.2fs, %zu notes\n", std::chrono::duration<double> (t1 - t0).count(), r.notes.size());
    for (const auto& n : r.notes)
        if (n.polyConf >= nf::polyConfidenceThreshold (sens))
            std::printf ("%.4f %.4f %.3f %.3f %.3f\n", n.inStart (r.analysis.hop) / 44100.0, n.inEnd (r.analysis.hop) / 44100.0,
                         (double) n.origCenter, n.polyAmp.empty() ? 0.0 : (double) *std::max_element (n.polyAmp.begin(), n.polyAmp.end()),
                         (double) n.polyConf);
}
