#pragma once

#include <cstring>

#include <juce_audio_devices/juce_audio_devices.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include "Reel.h"
#include "RecordingStream.h"
#include "Varispeed.h"
#include "Timecode.h"
#include "TapeStock.h"
#include "NoiseReduction.h"
#include "SpoolMonitor.h"
#include "ReverseFeeder.h"
#include "RouteHost.h"
#include "../Network/NetReceiver.h"
#include <map>

namespace hawthorne
{

//==============================================================================
/**
    The multitrack machine (up to 96 tracks).

    Realtime rules (audio thread):
      - no locks, no allocation, no file I/O
      - shared structures (playback graph, record pass) are swapped in via atomic
        pointers; the message thread only frees the old one after the audio
        thread has completed at least two further callbacks.

    All public non-const methods are message-thread only unless stated.
*/
class TapeEngine : public juce::AudioIODeviceCallback
{
public:
    TapeEngine();
    ~TapeEngine() override;

    //==========================================================================
    void setReel (Reel*);
    Reel* getReel() const noexcept { return reel; }

    //==========================================================================
    // Transport. Return an empty string on success, or a user-facing error.
    juce::String play();            // (while playing backwards: forwards again, still rolling)
    /** Reverse play: roll the tape backwards (from stop, or turning round while playing).
        Never records; PLAY goes forwards again, STOP stops. */
    juce::String playReverse();
    bool isReversing() const noexcept { return reverseA.load(); }
    /** REVERSE, latched: the transport's direction. While it's on, PLAY plays backwards and REC
        records backwards (the take lands on the tape reversed); off again turns the tape round. */
    juce::String setReverseMode (bool on);
    bool getReverseMode() const noexcept { return reverseLatch.load(); }
    juce::String record();          // from stop: roll + record; while playing: punch in
    void punchOut();                // stop recording, keep rolling
    void stop();
    void locate (juce::int64 samplePos);

    /** Locate like a real machine: spool there in fast wind (accelerate, brake,
        a little overshoot, creep back). Instant if wind physics is off, or while
        chasing. If the tape was playing, it plays again on arrival. */
    void windTo (juce::int64 samplePos, bool rollAfter = false, bool spoolAlways = false);
    /** FFWD (+1) / REW (-1): spool at full speed towards the end / the head of the reel
        until STOP or PLAY (always a real wind, whatever the wind physics setting). */
    void spoolWind (int direction);
    void setWindPhysics (bool on) noexcept { windPhysics = on; windPhysicsA = on; if (on && windStyle == 0) windStyle = 2; }
    /** How locating spools: 0 instant, 1 quick wind (fast brakes, lands straight on it),
        2 realistic wind (a big machine: slow to speed up and stop, overshoots, creeps back). */
    void setWindStyle (int s) noexcept { windStyle = juce::jlimit (0, 2, s); setWindPhysics (windStyle > 0); }
    int  getWindStyle() const noexcept { return windPhysics ? windStyle : 0; }
    /** Will it roll (PLAY) when the wind stops? */
    bool willRollAfterWind() const noexcept { return wind.active && wind.rollAfter; }
    /** Lifter defeat: hear the tape (the "chatter") while it spools. Monitor only. */
    void setLifterDefeat (bool on);
    bool getLifterDefeat() const noexcept  { return lifterDefeat.load(); }

    /** INPUT: armed tracks always play their inputs. Off (auto input, as on tape): an armed
        track hears its input when stopped or recording, and the tape when just playing back. */
    void setInputMonitor (bool on)          { inputMonitor = on; }
    /** MELVILLE makes the click and LTC from its own clock: this machine makes neither. */
    void setClockElsewhere (bool b)         { clockElsewhere = b; }
    /** MELVILLE: the master out always plays the master tape (TWAIN's MIX / 2-TRACK is the
        desk-or-tape switch), so there's no TAPE button. */
    void setMasterAlwaysTape (bool b)       { masterAlwaysTape = b; if (b) monitorMasterFlag = true; }
    bool getInputMonitor() const noexcept   { return inputMonitor.load(); }
    bool isSpoolOverviewReady() const noexcept { return spool.isReady(); }
    /** Hawthorne Route: another program is playing into the virtual ASIO driver (inputs ROUTE 1-32). */
    bool isRouteConnected() const noexcept     { return route.isConnected(); }
    int getRouteLatency() const noexcept       { return route.getLatency(); }
    bool getWindPhysics() const noexcept   { return windPhysics; }
    /** -1 rewinding, +1 fast forwarding, 0 not spooling. */
    int getWindDirection() const noexcept  { return wind.active ? (wind.vel < 0.0 ? -1 : wind.vel > 0.0 ? 1 : (wind.target < wind.pos ? -1 : 1)) : 0; }
    juce::int64 getWindTarget() const noexcept { return wind.active ? wind.target : position.load(); }

    //==========================================================================
    // Speed: the deck's IPS switch and varispeed. Tape speed relative to the
    // reel = deckIps / reel ips * (1 + varispeed %). Recording at a different
    // speed lands on tape like a real machine (plays back shifted at normal speed).
    // Not while recording. save = false while a knob is being dragged.
    juce::String setSpeed (double deckIps, bool variOn, double variPercent, bool save = true);
    double getTargetSpeed() const noexcept { return targetRate.load(); }
    double getSpeed() const noexcept       { return currentRate.load(); }   // what the tape is doing now
    // VARI: an octave each way - half speed (-50 %) to twice the speed (+100 %), -12 .. +12 st on any deck speed
    static constexpr double minVarispeedPercent = -50.0, maxVarispeedPercent = 100.0;
    static constexpr double maxSpeedRatio = 4.0 * (1.0 + maxVarispeedPercent / 100.0);   // 7.5 ips reel on a 30 ips deck, VARI at the top

    bool isPlaying() const noexcept    { return playing.load(); }
    bool isRecording() const noexcept  { return recording.load(); }
    juce::int64 getPosition() const noexcept { return position.load(); }

    //==========================================================================
    // Tracks
    void setArmed (int track, bool);
    bool isArmed (int track) const noexcept { return armed[(size_t) track].load(); }
    void setInput (int track, int absoluteInputChannel);

    int getNumTracks() const noexcept { return numTracks.load(); }

    // Routing (swapped in atomically for the audio thread; saved with the reel)
    void setTrackToMix (int track, bool);
    void setTrackOutputs (int track, const ChannelList& deviceOutputs);
    void setMasterInputs (int side, const ChannelList& deviceInputs);    // side 0 = L, 1 = R
    void setMasterOutputs (int side, const ChannelList& deviceOutputs);

    //==========================================================================
    // Tempo, click and timecode
    /** The reel's tempo (bpm <= 0 = none). Message thread; read by the audio thread. */
    void setTempo (double bpm, int beatsPerBar, double barOne) noexcept;
    /** Click on/off and level; it plays on the reel's click outputs (routing) while the tape rolls. */
    void setClick (bool on, double levelDb);
    void setClickToMaster (bool on);        // also play the click in the master outputs
    void setClickOutputs (const ChannelList& deviceOutputs);
    /** Timecode format: rate and the timecode at tape zero. */
    void setTimecodeFormat (timecode::Rate, double startSeconds);
    void setLtcOutputs (const ChannelList& deviceOutputs, double levelDb);
    /** Timecode at a tape position (reel samples), in frames since 00:00:00:00 (fractional). */
    double timecodeFramesAt (double tapePos) const noexcept;
    timecode::Rate getTimecodeRate() const noexcept { return (timecode::Rate) tcRate.load(); }
    double getTimecodeStart() const noexcept        { return tcStart.load(); }

    /** Chase: follow incoming timecode (locate, roll, hold sync, stop). */
    enum class ChaseSource { off = 0, ltc, mtc };
    void setChase (ChaseSource, int ltcInputChannel = -1);
    ChaseSource getChase() const noexcept { return (ChaseSource) chaseSource.load(); }
    /** MTC (or anything else) came in: tcSeconds of real time since 00:00:00:00, at a
        Time::getMillisecondCounterHiRes() moment. Any thread. */
    void pushTimecode (double tcSeconds, double atMs) noexcept;
    struct ChaseStatus { bool receiving = false, running = false, locked = false; double tcSeconds = 0.0, errorMs = 0.0; };
    ChaseStatus getChaseStatus() const noexcept;

    /** For MTC out: where the tape is, at a moment on the hi-res clock. Any thread. */
    struct TapeSnapshot { double tapePos = 0.0, rate = 0.0, atMs = 0.0, sampleRate = 48000.0; bool rolling = false; };
    TapeSnapshot getTapeSnapshot() const noexcept;

    /** Hawthorne Link: network inputs (ids NetReceiver::inputBase + ...) become available
        anywhere a device input can be patched. Set before the audio starts. */
    void setNetworkReceiver (NetReceiver* r) noexcept { netRx = r; }
    /** Inside MELVILLE: MELVILLE runs the receiver's audio each block; Hawthorne only tells
        the senders where the tape is. */
    void setNetworkProcessedElsewhere (bool b) noexcept { netElsewhere = b; }
    /** Inside MELVILLE: called on the audio thread each block, with where an input sample at
        the block's start lands on tape, the tape speed (0 stopped) and the sync flags. */
    std::function<void (double tapeAtStart, double tapePerSample, int flags)> onTapeSync;
    /** Message thread, when recording starts: how late (samples) a device input hears what's on it
        (inside MELVILLE, a block for something that runs after Hawthorne); recorded that much earlier. */
    std::function<int (int deviceInput)> inputLateness;
    /** Inside MELVILLE: each track records whatever is cabled to its TRACK IN jack on
        MELVILLE's patchbay (device input t), and the 2-track master takes its MASTER IN jacks
        (ROUTE master L / R), LTC chase reads its LTC IN jack (device input 96), and the only
        device output is the click (its CLICK jack); tracks, master and LTC leave by their own
        jacks, and no track feeds Hawthorne's own mix (the desk mixes). Whatever the reel's own
        routing says. */
    void setInputsFromPatchbay (bool b) { patchbayInputs = b; rebuildRouting(); }
    bool areInputsFromPatchbay() const noexcept { return patchbayInputs; }
    int trackInputChannel (int t) const noexcept;

    //==========================================================================
    // Masters: stereo mixes recorded onto the reel, aligned with its tracks
    void setActiveMaster (int index);           // the master on the machine (-1 = none)
    void setMasterArmed (bool);
    bool isMasterArmed() const noexcept       { return masterArmedFlag.load(); }
    void setMonitorMaster (bool);               // hear the master tape instead of the live mix
    bool isMonitoringMaster() const noexcept  { return monitorMasterFlag.load(); }
    /** Rebuild playback after masters were added / renamed / removed. */
    void mastersChanged();

    //==========================================================================
    // Latency. Round trip = out -> (cable or outboard) -> in, in samples.
    /** Measured interface round trip (loopback cable); <= 0 = trust the driver's figure. */
    void setMeasuredRoundTrip (int samples)   { measuredRoundTrip = samples; }
    int  getReportedRoundTrip() const noexcept { return latencySamples.load(); }
    int  getRoundTrip() const noexcept;        // what compensation actually uses
    /** How far behind the tape the master bus is right now (when inputs are patched to it). */
    int  getMasterBusLatency() const noexcept;

    enum class PingState { idle, running, done, failed };
    /** Sends one click out of a device output and times it back in on an input.
        The click is audible on that output - use an unused one. */
    bool startPing (int outputChannel, int inputChannel);
    PingState getPingState() const noexcept   { return pingState.load(); }
    int getPingResult() const noexcept        { return pingResult.load(); }

    /** Peak since last call (0..1+). Safe from the message thread. */
    float popTrackPeak (int track) noexcept { return trackPeak[(size_t) track].exchange (0.0f); }
    float popMasterPeak (int ch) noexcept   { return masterPeak[(size_t) (ch & 1)].exchange (0.0f); }

    /** RMS since last call (for VU meters). Safe from the message thread. */
    float popTrackRms (int track) noexcept  { return trackEnergy[(size_t) track].pop(); }
    float popMasterRms (int ch) noexcept    { return masterEnergy[(size_t) (ch & 1)].pop(); }

    //==========================================================================
    // Status
    double getDeviceSampleRate() const noexcept { return deviceSampleRate.load(); }
    int    getBlockSize() const noexcept        { return blockSize.load(); }
    int    getLatencySamples() const noexcept   { return latencySamples.load(); }
    bool   isDeviceRunning() const noexcept     { return deviceRunning.load(); }
    juce::int64 getDroppedSamples() const noexcept  { return droppedTotal.load(); }
    juce::int64 getPlaybackUnderruns() const noexcept { return playbackUnderruns.load(); }
    juce::StringArray getInputChannelNames() const  { return inputNames; }
    juce::StringArray getOutputChannelNames() const { return outputNames; }
    int getNumArmedTracks() const noexcept;
    /** Seconds of recording possible on the reel's disk with the armed tracks. */
    double getRecordTimeRemainingSeconds() const;
    /** Length of a track's tape in samples (0 = blank). Message thread. */
    juce::int64 getTapeLength (int track) const;
    /** Length of the reel (longest track). Message thread. */
    juce::int64 getReelLength() const;
    /** Peak disk-buffer fill seen during the current/last take, 0..1. */
    float getDiskBufferPeak() const noexcept { return diskBufferPeak.load(); }

    /** Call ~10-30 times a second from the message thread. Handles crash-safety
        bookkeeping, device loss, disk errors and low disk space. */
    void tick();

    //==========================================================================
    // Autolocator: punch IN / OUT points, auto punch (with pre / post roll),
    // rehearse (monitor switches, nothing recorded) and cycle (loop).
    // Punches are sample-accurate at normal speed, with a 10 ms crossfade
    // against what was on the tape.
    void setPunchPoints (juce::int64 in, juce::int64 out);   // -1 = not set
    juce::int64 getPunchIn() const noexcept  { return reel != nullptr ? reel->punchIn : -1; }
    juce::int64 getPunchOut() const noexcept { return reel != nullptr ? reel->punchOut : -1; }
    void setAutoPunch (bool on);
    bool getAutoPunch() const noexcept       { return reel != nullptr && reel->autoPunch; }
    void setRehearse (bool on);
    bool getRehearse() const noexcept        { return reel != nullptr && reel->rehearse; }
    void setCycle (bool on);
    bool getCycle() const noexcept           { return reel != nullptr && reel->cycle; }
    void setRolls (double preSeconds, double postSeconds);
    double getPreRoll() const noexcept       { return reel != nullptr ? reel->preRoll : 2.0; }
    double getPostRoll() const noexcept      { return reel != nullptr ? reel->postRoll : 1.0; }
    /** REC with AUTO on: spool to the pre-roll, play, punch in and out at the points. */
    juce::String autoRecord();
    bool isAutoPunching() const noexcept     { return apSession.load(); }
    /** Punch out while rolling, with the crossfade (REC pressed again). */
    void punchOutSmooth();

    /** Called on the message thread with anything the user must know about. */
    std::function<void (const juce::String& title, const juce::String& message)> onAlert;

    /** Called on the message thread after every take; the entry is already in the take log. */
    std::function<void (const TakeEntry&)> onTakeLogged;

    //==========================================================================
    // Tunables (exposed for tests)
    static constexpr double fifoSeconds          = 20.0;     // per track, reduced when many tracks are armed
    static constexpr double fifoBudgetBytes      = 256.0 * 1024.0 * 1024.0;
    static constexpr double flushIntervalSeconds = 1.0;
    static constexpr juce::int64 minFreeBytesToRecord = 500LL * 1024 * 1024;
    static constexpr juce::int64 stopRecordingBelowBytes = 200LL * 1024 * 1024;
    int fifoSizeOverride = 0; // tests only

    //==========================================================================
    // Device-independent entry points (used by the callback and by tests)
    void prepare (double sampleRate, int maxBlockSize,
                  const juce::BigInteger& activeInputs, const juce::StringArray& inputChannelNames,
                  const juce::BigInteger& activeOutputs, const juce::StringArray& outputChannelNames,
                  int inputLatency, int outputLatency);
    void process (const float* const* inputs, int numInputs,
                  float* const* outputs, int numOutputs, int numSamples) noexcept;
    void release();

    // juce::AudioIODeviceCallback
    void audioDeviceIOCallbackWithContext (const float* const* inputChannelData, int numInputChannels,
                                           float* const* outputChannelData, int numOutputChannels,
                                           int numSamples, const juce::AudioIODeviceCallbackContext&) override;
    void audioDeviceAboutToStart (juce::AudioIODevice*) override;
    void audioDeviceStopped() override;
    void audioDeviceError (const juce::String& errorMessage) override;

private:
    //==========================================================================
    struct Segment
    {
        juce::AudioFormatReader* reader = nullptr;
        juce::int64 start = 0, end = 0, fileStart = 0;
    };

    struct PlaybackGraph
    {
        std::vector<std::shared_ptr<juce::BufferingAudioReader>> keepAlive;
        std::array<std::vector<Segment>, kMaxTracks> tracks;
        std::array<std::vector<Segment>, 2> master;     // the active master, L / R
    };

    struct RoutingTable
    {
        std::array<int, kMaxTracks>              input;     // absolute device input, -1 = none
        std::array<bool, kMaxTracks>             toMix;
        std::array<std::vector<int>, kMaxTracks> outputs;   // absolute device outputs
        std::array<std::vector<int>, 2>          masterIn, masterOut;
        bool hasReturns = false;  // inputs patched to the master: internal mix is delayed to meet them
        std::vector<int> clickOut, ltcOut;
    };

    /** Simple ring-buffer delay (audio thread only after prepare). */
    struct Delay
    {
        juce::AudioBuffer<float> buf;
        int write = 0;
        void prepare (int maxDelay) { buf.setSize (1, juce::jmax (1, maxDelay) + 1); buf.clear(); write = 0; }
        void process (float* data, int n, int delay) noexcept
        {
            const int size = buf.getNumSamples();
            delay = juce::jlimit (0, size - 1, delay);
            auto* b = buf.getWritePointer (0);
            for (int i = 0; i < n; ++i)
            {
                b[write] = data[i];
                int r = write - delay; if (r < 0) r += size;
                data[i] = b[r];
                if (++write == size) write = 0;
            }
        }
    };

    struct RecordPass
    {
        std::array<std::shared_ptr<RecordingStream>, kMaxTracks> streams;
        std::array<std::shared_ptr<RecordingStream>, 2> masterStreams;
        juce::String masterName;
        int masterLatency = 0;
        int latency = 0;
        double rate = 1.0;                                   // constant for the whole pass
        bool crossfade = false;                              // punched in on a rolling tape: fade in over the old
        bool reverse = false;                                // the tape runs backwards: written reversed when the pass ends
        std::atomic<int> mode { 0 };                         // 0 not started, 1 straight to tape, 2 resampled (varispeed)
        std::atomic<juce::int64> trackStart { RecordingStream::notStarted }, masterStart { RecordingStream::notStarted };   // first tape sample written
        RecordResampler trackRs, masterRs;
        std::array<int, kMaxTracks> rsChannel;               // track -> trackRs channel
    };

    //==========================================================================
    void processBlock (const float* const* inputs, int numInputs,
                       float* const* outputs, int numOutputs, int numSamples) noexcept;

    juce::String checkCanRoll() const;
    juce::String beginRecordPass (bool pendingStart = false, bool reverse = false);
    void endRecordPass();
    void rebuildPlaybackGraph();
    void rebuildRouting();
    void primeReaders (juce::int64 pos, bool wait = true);
    bool waitForAudioThread();
    template <typename T> void retire (std::unique_ptr<T>);
    std::shared_ptr<juce::BufferingAudioReader> getReader (const juce::File&, const juce::String& key, bool& isNew);
    void primeSegment (const Segment&, juce::int64 pos, bool waitUntilLoaded);
    void alert (const juce::String& title, const juce::String& msg);
    bool saveReel();

    //==========================================================================
    Reel* reel = nullptr;
    juce::AudioFormatManager formatManager;
    juce::TimeSliceThread prefetchThread { "Hawthorne Playback Prefetch" };
    DiskWriterThread diskThread;
    std::map<juce::String, std::shared_ptr<juce::BufferingAudioReader>> readerCache;
    std::map<juce::String, int> tapeGeneration;   // file path -> bumped whenever the tape changes

    std::atomic<PlaybackGraph*> graph { nullptr };
    std::atomic<RecordPass*>    pass  { nullptr };
    std::atomic<RoutingTable*>  routing { nullptr };
    std::unique_ptr<RoutingTable> ownedRouting;
    std::unique_ptr<PlaybackGraph> ownedGraph;
    std::unique_ptr<RecordPass>    ownedPass;
    std::vector<std::shared_ptr<void>> graveyard; // things we could not prove were released

    std::atomic<bool> playing { false }, recording { false };

    // Autolocator
    std::atomic<bool> apSession { false }, cycleOn { false }, rehearseOn { false }, passEnded { false }, fadeOutReq { false };
    std::atomic<juce::int64> apInB { -1 }, apOutB { -1 }, loopS { -1 }, loopE { -1 };
    std::atomic<RecordPass*> pendingPass { nullptr };
    std::atomic<PlaybackGraph*> standbyGraph { nullptr };   // cycle: primed at the loop start, swapped in at the jump
    std::unique_ptr<PlaybackGraph> ownedGraphB;
    juce::SpinLock graphSwapLock;
    std::atomic<int> loopJumps { 0 };
    std::atomic<bool> windPhysicsA { false }, loopWindReq { false };   // cycle with wind physics: spool back, don't jump
    int loopJumpsSeen = 0;
    juce::int64 apPostStop = -1;
    void updateLoopRegion();
    std::unique_ptr<PlaybackGraph> makeGraph (const juce::String& keySuffix, juce::int64 primeAt);
    // punch crossfades (audio thread)
    static constexpr int ringLen = 32768;
    juce::HeapBlock<float> rawRing;               // the tape just read, per track (for crossfading punches)
    int ringWrite = 0, fadeLen = 480, fadeInLeft = 0, fadeOutLeft = 0;
    bool fadeOutActive = false;
    juce::int64 ringValid = 0, ringNextPos = -1;
    std::atomic<juce::int64> position { 0 };
    double posFrac = 0.0;                                  // audio thread: sub-sample tape position
    std::atomic<double> targetRate { 1.0 }, currentRate { 1.0 };
    std::atomic<NetReceiver*> netRx { nullptr };
    std::atomic<bool> netElsewhere { false };
    bool patchbayInputs = false;

    // Tempo / click (audio thread reads)
    std::atomic<double> tempoSpb { 0.0 }, tempoBarOne { 0.0 }, clickGain { 0.25 };
    std::atomic<int> tempoBpb { 4 };
    std::atomic<bool> clickOn { false }, clickToMaster { false };

    // Tape wind (message thread)
    struct Wind
    {
        bool active = false, braking = false, creeping = false, rollAfter = false, moved = false;
        bool settling = false;                          // brakes on: the tape springs back and settles
        juce::int64 target = 0;
        double pos = 0.0, vel = 0.0, lastMs = 0.0;     // samples, samples/s
        double settleFrom = 0.0, settleAmp = 0.0, settleT = 0.0, peakV = 0.0, lastDir = 1.0;
    };
    bool windPhysics = false;
    int windStyle = 2;
    Wind wind;
    std::atomic<bool> lifterDefeat { false }, windActiveA { false }, inputMonitor { false }, clockElsewhere { false }, masterAlwaysTape { false };
    std::atomic<double> windPosA { 0.0 }, windVelA { 0.0 };
    SpoolMonitor spool;
    ReverseFeeder reverseFeed;
    std::atomic<bool> reverseA { false };
    std::atomic<bool> reverseLatch { false };
    juce::String recordReverse();
    int reverseHold = 0;                     // audio thread: samples still read from the feeder after turning forwards
    void feedReverseFiles();
    RouteHost route;
    int routeInfoTicks = 0;
    juce::HeapBlock<float> spoolBuf;
    void requestSpool();
    void windStep();
    void windFinish (juce::int64 at);
    void windCancel();
    juce::int64 clickLastBeat = 0;
    bool clickWasRolling = false;
    double clickPhase = 0.0, clickEnv = 0.0, clickFreq = 1000.0;

    // Timecode out
    std::atomic<int> tcRate { 1 };
    std::atomic<double> tcStart { 0.0 }, ltcGain { 0.3 };
    timecode::LtcEncoder ltcEncoder;

    // Chase
    std::atomic<int> chaseSource { 0 }, ltcInput { -1 };
    timecode::LtcDecoder ltcDecoder;
    juce::int64 ltcDecoderCount = 0;
    std::atomic<double> obsTc { 0.0 }, obsPrevTc { 0.0 };
    std::atomic<juce::int64> obsDev { -1 }, obsPrevDev { -1 };
    std::atomic<juce::int64> pendingStart { -1 };       // device sample at which a chase roll begins
    std::atomic<bool> chaseRolling { false }, chaseLocked { false };
    std::atomic<double> chaseErrMs { 0.0 };
    double chaseRate = 1.0;
    void chaseTick();
    void observe (double tcSeconds, juce::int64 devSample) noexcept;
    double chaseTarget (juce::int64 devSample) const noexcept;    // tape position the timecode says, at a device sample

    // Published each callback (for MTC timing and chase)
    std::atomic<juce::int64> pubClock { 0 };
    std::atomic<double> pubMs { 0.0 }, pubTapePos { 0.0 }, pubRate { 0.0 };
    std::atomic<bool> pubRolling { false };

    // Tape emulation (the reel's stock)
    std::atomic<int> tapeStock { 0 }, machineA { 0 }, masterMachineA { 0 }, masterStockA { 0 };
    tape::Shared masterShared;                          // audio thread
    int masterSharedKey = -1;
    std::array<tape::RecordChannel, 2> masterRec;
    std::array<tape::PlaybackChannel, 2> masterPlay;
    std::atomic<double> reelIps { 15.0 };
    std::atomic<bool> tapeReset { true };
    tape::Shared tapeShared;                            // audio thread
    double tapeSharedIps = -1.0;
    int tapeSharedStock = -1;
    std::unique_ptr<std::array<tape::RecordChannel, kMaxTracks>> tapeRec;
    std::unique_ptr<std::array<tape::PlaybackChannel, kMaxTracks>> tapePlay;
    tape::Flutter flutter, masterFlutter;               // each machine's own transport
    double wfPrev = 1.0;
    juce::HeapBlock<float> tapeRecBuf, flutterFast, flutterScrape, masterFast, masterScrape;
    bool flutterOn = false, masterFlutterOn = false;    // this block
    int customSeen = -1, customMasterSeen = -1;         // tape::customSlot versions
public:
    /** The record path's added latency for this reel's stock (compensated when recording). */
    juce::uint32 ditherSeed = 0x2545f491u;           // (audio thread: the digital recorders' dither)
    int getTapeLatency() const noexcept { return tapeStock.load() != 0 && machineA.load() != tape::noMultitrackMachine ? tape::recordLatency : 0; }
    /** Machine models (changeable): the multitrack, and the 2-track for the master. */
    void setMachine (int multitrackMachine);
    void setMasterMachine (int twoTrackMachine);
    /** Puts a machine built by the user on the deck (the reel keeps its own copy of the parts). */
    /** Puts a built machine on the reel. `save` false: heard at once, but the reel isn't written
        to disk (while a knob in the builder is still moving - the caller saves when it settles). */
    void setCustomMachine (bool twoTrack, const tape::MachineParts& parts, const juce::String& name, bool save = true);
    /** Noise reduction (nr::System) for the reel, and each track's NR switch (nr::Mode). */
    void setNoiseReduction (int system);
    int  getNoiseReduction() const noexcept { return nrSystemA.load(); }
    void setTrackNr (int track, int mode);
    /** Noise reduction on the active master's 2-track. */
    void setMasterNr (int system);
    int  getMasterNr() const noexcept { return masterNrA.load(); }
    /** Alignment (calibration) of the multitrack: operating level (dB over 185 nWb/m) and
        record bias (dB of overbias at 10 kHz). Printed into what's recorded from now on. */
    void setAlignment (int levelDb, double biasDb);
    /** The line-up oscillator at 0 VU into every track (0 = off; else 100, 1000 or 10000 Hz). */
    void setOscillator (int hz) { oscHz = hz; }
    int  getOscillator() const noexcept { return oscHz.load(); }
    int  getTrackNr (int track) const noexcept { return juce::isPositiveAndBelow (track, kMaxTracks) ? nrModeA[(size_t) track].load() : 0; }
private:
    std::atomic<int> nrSystemA { 0 }, masterNrA { 0 }, oscHz { 0 }, alignLevelA { 0 }, alignVersion { 0 };
    std::atomic<double> alignBiasA { 3.0 };
    int masterNrKey = -1;
    nr::Settings masterNrSettings;
    std::array<nr::Channel, 2> masterEnc, masterDec;
    std::array<bool, 2> masterDecLive {};
    double oscPhase = 0.0;
    juce::HeapBlock<float> oscBuf, oscMonBuf;
    std::array<std::atomic<int>, kMaxTracks> nrModeA {};
    nr::Settings nrSettings;                            // audio thread
    std::unique_ptr<std::array<nr::Channel, kMaxTracks>> nrEnc, nrDec;
    std::array<bool, kMaxTracks> nrDecLive {};
    juce::HeapBlock<float> nrBuf;

    juce::HeapBlock<double> tapePosBuf;                 // tape position of every sample in a block
    juce::AudioBuffer<float> clickBuf;
    static constexpr int vsChunk = 256;                    // varispeed processes at most this many samples at once
    int vsMaxHalfSpan = 0;
    juce::HeapBlock<float> vsWeights, vsSpan, pokeBuf;
    juce::HeapBlock<int> vsOffset;
    bool readTapeSpan (const std::vector<Segment>&, juce::int64 start, int len, float* dest) noexcept;
    std::atomic<int> numTracks { kDefaultTracks };
    std::array<std::atomic<bool>, kMaxTracks> armed;
    std::array<std::atomic<float>, kMaxTracks> trackPeak;
    std::array<std::atomic<float>, 2> masterPeak;

    /** Mean square since the UI last looked. The sum and the sample count travel together in one
        atomic word, so the UI never takes a sum without its count (or the reverse) - the needle
        jumping when the two got split. A look between two audio blocks (no new samples yet, as
        happens whenever the screen runs faster than the audio blocks come - more often with many
        tracks and a bigger buffer) keeps the last level instead of reading silence, so the needle
        doesn't dip and flick back. */
    struct Energy
    {
        std::atomic<juce::uint64> packed { 0 };     // high 32: samples; low 32: the float sum
        float last = 0.0f;                          // (UI thread only)
        int idle = 0;                               // looks in a row with nothing new (UI thread)

        static juce::uint64 pack (float s, juce::uint32 n) noexcept
        {
            juce::uint32 bits; std::memcpy (&bits, &s, 4);
            return ((juce::uint64) n << 32) | bits;
        }
        static void unpack (juce::uint64 v, float& s, juce::uint32& n) noexcept
        {
            const auto bits = (juce::uint32) (v & 0xffffffffu); std::memcpy (&s, &bits, 4);
            n = (juce::uint32) (v >> 32);
        }

        void add (const float* d, int n) noexcept   // audio thread
        {
            float s = 0.0f;
            if (d != nullptr)
                for (int i = 0; i < n; ++i) s += d[i] * d[i];
            auto cur = packed.load (std::memory_order_relaxed);
            for (;;)                                 // (only ever races the UI's exchange: a retry at most)
            {
                float cs; juce::uint32 cn; unpack (cur, cs, cn);
                if (cn > (1u << 30)) { cs = 0.0f; cn = 0; }   // the UI hasn't looked in a long while: start again
                if (packed.compare_exchange_weak (cur, pack (cs + s, cn + (juce::uint32) n),
                                                  std::memory_order_release, std::memory_order_relaxed))
                    break;
            }
        }

        float pop() noexcept                        // UI thread
        {
            float s; juce::uint32 n;
            unpack (packed.exchange (0, std::memory_order_acquire), s, n);
            if (n > 0) { last = std::sqrt (juce::jmax (0.0f, s) / (float) n); idle = 0; }
            else if (++idle > 8) last = 0.0f;       // the audio has stopped altogether: fall back
            return last;
        }
    };
    std::array<Energy, kMaxTracks> trackEnergy;
    std::array<Energy, 2> masterEnergy;

    // Device state
    std::atomic<bool>   deviceRunning { false }, deviceLost { false };
    std::atomic<double> deviceSampleRate { 0.0 };
    std::atomic<int>    blockSize { 0 }, latencySamples { 0 };
    std::atomic<juce::uint64> callbackCount { 0 };
    juce::StringArray inputNames, outputNames;
    std::array<int, 256> absToActive {}, absToActiveOut {};
    juce::AudioBuffer<float> mixBus, returnBus, masterTapeBus;
    std::array<Delay, 2> returnsDelayLine;
    std::atomic<bool> masterArmedFlag { false }, monitorMasterFlag { false };
    std::atomic<int>  measuredRoundTrip { 0 };

    // Ping (latency measurement)
    std::atomic<PingState> pingState { PingState::idle };
    std::atomic<int> pingOut { -1 }, pingIn { -1 }, pingResult { 0 };
    std::atomic<bool> pingRequested { false };
    juce::int64 deviceClock = 0, pingSentAt = -1;
    int maxBlock = 0;
    juce::AudioBuffer<float> trackBuffers, zeros;
    juce::AudioBuffer<float> crosstalkBuffers;          // what each track's head picks up from its neighbours (this block)
    std::array<float, kMaxTracks> crosstalkLow {};      // each one's low-frequency rise (a one-pole low-pass state)

    std::atomic<juce::int64> droppedTotal { 0 }, droppedBeforePass { 0 }, playbackUnderruns { 0 };
    std::atomic<float> diskBufferPeak { 0.0f };
    juce::String pendingDeviceError;
    juce::CriticalSection deviceErrorLock;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (TapeEngine)
};

} // namespace hawthorne
