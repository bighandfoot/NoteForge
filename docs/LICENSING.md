# Licensing guide for the NoteForge owner

Plain-language notes, not legal advice. Items marked (?) are unverified. Last checked: 2026-12-18.

## 1. What you can do today, at no cost

NoteForge is free software under **AGPLv3**, and it uses **JUCE 8.0.9 under JUCE's AGPLv3 option**. That means:

- No royalties or fees to JUCE, Steinberg or anyone else.
- You may give it away, take donations, take sponsorships, or even sell binaries, as long as everyone who gets the plugin can also get the complete source under AGPLv3 (and may redistribute it).
- JUCE 8 has no splash-screen requirement.
- Anyone may fork it under the same terms.

### What you must do when you distribute binaries
1. Include the `LICENSE` file (full AGPLv3 text), `THIRD_PARTY_NOTICES.md` and `docs/licenses/` (basic-pitch's Apache-2.0 licence and NOTICE) in the download.
2. Offer the corresponding source (a link to the repository at the matching tag is enough, and state it in the release notes). Keep it online as long as you distribute the binary.
3. Keep copyright and licence notices in source files.
4. The installer (`installer/`) and the FL bridge script (`Tools/fl-bridge/`) are part of the release; they are already in the repository, so linking the repo covers them.

### Gaps found in this audit
Already fine: `LICENSE` holds the full AGPLv3 text, and the installer, FL bridge script and README images are in the repository.

| Gap | Fix | Type |
|---|---|---|
| No copyright/licence header in any source file, no SPDX tags | Add `// SPDX-License-Identifier: AGPL-3.0-only` and a copyright line | Touches .cpp/.h, so deferred |
| Piano sample licence text not archived | Save a copy of the Iowa MIS terms page (date it) in `Resources/piano/` | Docs, owner action |
| Release zip contents unknown | Make sure `LICENSE` and `THIRD_PARTY_NOTICES.md` are inside it | Release process |
| No copyright holder name in README | Add "Copyright (c) <year> <your name>" | Docs, owner action |

## 2. Component status

See `THIRD_PARTY_NOTICES.md`. Everything bundled is compatible with AGPLv3.

- **VST3 SDK**: JUCE 8.0.9 bundles SDK **3.7.12**, which is dual GPLv3 / Steinberg proprietary. You use the GPLv3 side, which is fine for AGPLv3. The SDK became MIT in version 3.8 (Oct 2025), but your JUCE does not include 3.8; a later JUCE release may. The "VST logo" is optional under MIT and not needed. Use "VST" only descriptively ("VST3 plugin"); it is a Steinberg trademark.
- **Piano samples**: University of Iowa MIS says its recordings are free for any use. This is the one item with weak paper trail (see gaps). Low risk, but archive the terms. Piano audio is data, not code, and sample licences like this are independent of AGPL; to be safe the samples are described as separately licensed in the notices.
- **basic-pitch** (Spotify AB, Apache-2.0): the polyphonic detector embeds its model weights and a C++ port of its inference and note creation. No fee, no royalty; Apache-2.0 code may be included in AGPLv3/GPLv3 software. Duties: ship its licence and NOTICE (`docs/licenses/`, quoted in `THIRD_PARTY_NOTICES.md`), keep the attribution in the source headers, and say the files were modified (they say "ported"). Apache-2.0 also grants a patent licence from the contributors. A closed-source edition could keep it too (Apache-2.0 is permissive); only the notices are required.
- **MP3 decoding**: the JUCE MP3 decoder is enabled (`JUCE_USE_MP3AUDIOFORMAT=1`). Underlying decoder origin is not stated in the header (?). MP3 patents have expired. If you want zero doubt, you can switch it off (build change, not done here).

## 3. If you ever want closed-source or a paid, non-AGPL version

AGPL requires releasing source of anything you distribute or offer over a network. For a closed-source product you need a JUCE commercial licence (check current terms at juce.com):

| Tier | Price (as verified by the lead) | Limit |
|---|---|---|
| Starter | Free | Up to US$20k per year revenue/funding, including donations and sponsorship |
| Indie | US$800 perpetual or US$40/month | Up to US$300k per year |
| Pro | Higher | Above that |

You would also need the VST3 SDK under its proprietary licence or MIT (3.8+), and to check all other components (the Iowa samples allow this). You can only relicense code you wrote; contributions from others need their agreement (a CLA) before you could close it.

## 4. Patent note

Celemony holds US patent 8,022,286, "Sound-object oriented analysis and note-object oriented processing of polyphonic sound recordings" (inventor Peter Neubäcker, filed 2009-03-05, priority 2008-03-07; Google Patents lists anticipated expiry 2029-06-15). It concerns Melodyne-DNA-style polyphonic note editing. NoteForge has a polyphonic mode. This document gives no opinion on infringement. **Consult a patent attorney before any commercial release**, and ideally before wide distribution. Patents are separate from copyright and from AGPL.

## 5. Trademarks

- Use "Melodyne", "DNA", "Auto-Tune", "FL Studio" and "VST" only to describe compatibility or comparison; never in the product name, logo or as if endorsed. The README already has a no-affiliation line.
- Check that the name "NoteForge" does not clash with an existing audio product before a commercial launch (not searched here).

## 6. Could NoteForge drop JUCE?

### Dependency map (counted from this tree)
- 43 source files (about 11,000 lines under Source/). Files that mention `juce`: 20 (all of Source/ui = 14, the 4 top-level Source files, Tests, Tools). Source/dsp (20 files) and Source/model (4 files) are almost JUCE-free: the only DSP file with JUCE use is `PianoSynth.cpp`. About 6,500 lines are in JUCE-using files, but most of the DSP core is portable. `FFT.cpp` is NoteForge's own.

| Subsystem | JUCE features used (rough usage counts) | Notes |
|---|---|---|
| Plugin wrapper / VST3 export | `juce_add_plugin`, AudioProcessor, AudioProcessorEditor, AudioProcessorValueTreeState (17), AudioPlayHead, MidiBuffer (9) | Biggest lock-in: parameters, state, bypass, host info |
| Audio buffers | AudioBuffer (23), LagrangeInterpolator (4) | Easy to replace with std::vector/own resampler |
| GUI | Component (33), Graphics (39), Colour (44), Slider (30), Path (13), Font (18), Image (9), PopupMenu (11), FileChooser, Desktop, Timer | Largest rewrite: custom note editor, spectrogram, mouse/keyboard handling, drag and drop of files |
| File I/O and decoding | File (30), AudioFormatManager, FLAC/WAV/OGG/MP3/AIFF readers, MemoryInputStream | Replaceable by dr_libs (public domain/MIT-0), stb_vorbis |
| Threading/timing | Thread (14), ScopedLock (38), SpinLock, CriticalSection, MessageManager (8), Timer (6) | std::thread/mutex plus a UI timer |
| State | ValueTree (12), MemoryBlock (7), XML | Own serialization (JSON/binary) |
| Strings/misc | String (126), Time (38), Random, var, URL | Mechanical to replace with std types |
| MIDI out (FL link) | MidiOutput (juce_audio_devices) | Needs a small WinMM wrapper (RtMidi is MIT-like) |
| FFT | None (own `Source/dsp/FFT.cpp`) | Already independent |

### Replacement options
| Option | Licence | Covers | Rough effort (one experienced dev, estimates, (?)) | Risks |
|---|---|---|---|---|
| VST3 SDK directly (3.8+) | MIT | Plugin layer only | 1-2 weeks for processor, params, state, bypass, tests | You still need a GUI; platform view embedding with HWND; a lot of boilerplate |
| CLAP | MIT | Plugin layer | 1-2 weeks | FL Studio's CLAP support is newer, and the user base is smaller than VST3 |
| iPlug2 | zlib-style | Wrapper + GUI (IGraphics/NanoVG) + VST3 | 4-8 weeks to port UI and wrapper | Custom controls must be rewritten; fewer docs; still needs file decoding and threading |
| DPF | ISC | Wrapper (VST3/CLAP/LV2) + simple NanoVG UI | 4-8 weeks | Less common on Windows, smaller community |
| VSTGUI | BSD-style | GUI only, pairs with the VST3 SDK | 3-5 weeks for GUI | Custom drawing of the note editor is still a lot |
| Dear ImGui / NanoVG | MIT / zlib | GUI only | 3-6 weeks | Needs a graphics backend and HWND glue; text input and accessibility are weaker |
| dr_libs / stb_vorbis / minimp3 | Public domain / MIT-0 / CC0-ish | Decoding | 2-4 days | Verify each licence; AIFF decoding needs a small custom reader |

**Estimate for a full JUCE-free port**: about 2-4 months of focused work for one developer (VST3 or CLAP wrapper plus a custom UI), with the DSP core mostly reusable as is. This would not remove AGPL obligations by itself unless the new stack's licences are permissive. It would remove the JUCE commercial-licence question for a closed-source release. Since the plugin is free and open-source today, **there is no licensing reason to drop JUCE now**; it only matters if you want a closed-source product, and then the Indie licence (US$800 once) is likely far cheaper than 2-4 months of work. The main risks of a rewrite are regressions in FL Studio behaviour and lost time.
