#pragma once

// A MixPlan is everything the audio thread needs to mix one block, prepared off the audio thread from
// the parameter tree and the open ports. Plans are immutable once handed to the engine; a parameter
// change produces a new plan that the engine adopts at the next block boundary.

#include "fx/effect.hpp"
#include "ports.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <vector>

namespace dc::mixd {

class RecorderTake;
struct SamplerTable;
class PlayerOutput;

inline constexpr int kMaxStrips = 65;     // 0 = master, 1..64 = tracks
inline constexpr int kMaxBlockFrames = 1024; // largest chunk the mixer processes at once
inline constexpr int kMaxInputPorts = 32;
inline constexpr int kMaxOutputBuses = 32;
inline constexpr int kMaxInputChannels = 64;

struct Destination {
    enum class Kind : std::uint8_t { Track, Master, Bus };
    Kind kind = Kind::Master;
    int index = 0; // track number or bus index
};

struct SendPlan {
    Destination dest;
    float gain = 1;
    bool preFader = false;
    int slot = 0; // 0..7, keeps the send's smoothing state across plans
};

enum class Tap : std::uint8_t { None, Pre, Post };

struct StripPlan {
    int id = 0;       // 0 = master, otherwise the track number
    int channels = 2; // 1 = mono, 2 = stereo (master is always 2)
    int input = -1;   // index into MixPlan::inputs, -1 = no device input
    int inputChannel = 0; // first channel of the input port (0-based)
    bool inputDisconnected = false;
    float gain = 1;   // linear, already 0 when muted or silenced by another track's solo
    float pan = 0;
    bool lowcut = false;
    double lowcutHz = 80;
    bool highcut = false;
    double highcutHz = 18000;
    std::vector<std::shared_ptr<FxSlot>> fx; // inserts after the filters, before the pre tap
    bool cue = false;
    std::vector<Destination> outputs;
    std::vector<SendPlan> sends;
    Tap shmTap = Tap::None; // export to shared memory slot id (pre: strip channels, post: stereo)
    int samplerBank = -1;   // input from the sampler: -1 = none, 0 = all banks, 1..8 = one bank
    int player = -1;        // input from a BGM player: -1 = none, 0..3
    int recordStream = -1;  // stream of MixPlan::take this strip is recorded to, -1 = not recorded
    // Fader-free recording mix (MixPlan::ignoreFaders): this strip's gain there (0 = muted, else 1;
    // solo does not apply) and whether other strips feed it (then it runs its own filters and effect
    // twins on that mix's input; otherwise that mix shares the strip's pre-fader signal).
    float unityGain = 1;
    bool receives = false;
    Tap recordTap = Tap::None;
    std::uint16_t meterId = 0;
};

// Per strip (0 = master, 1..64 = tracks): the effect slots the audio thread runs, in order. Slots
// whose effect is not loaded (VST3 loading or failed) are left out.
using FxRack = std::array<std::vector<std::shared_ptr<FxSlot>>, kMaxStrips>;

struct MixPlan {
    std::uint64_t generation = 0;
    int blockFrames = 256;
    std::vector<StripPlan> tracks; // processing order: every track comes before the tracks it feeds
    StripPlan master;
    std::vector<std::shared_ptr<InputPort>> inputs;
    std::vector<std::shared_ptr<OutputPort>> buses; // one stereo bus per output device in use
    int cueBus = -1;
    float cueGain = 1;
    // per input port: room for kMaxBlockFrames interleaved frames, filled by the engine each block
    mutable std::vector<std::vector<float>> inputScratch;
    std::shared_ptr<RecorderTake> take;           // per-track recording in progress (null = none)
    std::shared_ptr<const SamplerTable> sampler; // pads (null = sampler unused)
    std::array<std::shared_ptr<PlayerOutput>, 4> players; // BGM players (null = none); rendered once per block
    // /recorder/ignore_faders: recordings and the capture's audio come from a second mix in which every
    // fader is at 0 dB (mute and pan still apply). Effects on strips fed by other strips run as twins
    // there; VST3 effects have none and are skipped in that mix.
    bool ignoreFaders = false;
    float testToneGain = 0; // diagnostics: a sine added to the master input (mixd --test-tone)
    double testToneHz = 1000;
    // > 0: the test tone is a 50 ms burst starting at every multiple of this many seconds of QPC time
    // (mixd --test-pulse; lines up with dc-av-flash for the A/V sync check of recordings)
    double testPulseSeconds = 0;
};

} // namespace dc::mixd
