#include "TapeEngine.h"

namespace hawthorne
{

namespace
{
    inline float peakOf (const float* d, int n) noexcept
    {
        const auto r = juce::FloatVectorOperations::findMinAndMax (d, n);
        return juce::jmax (-r.getStart(), r.getEnd());
    }

    inline void raisePeak (std::atomic<float>& a, float v) noexcept
    {
        if (v > a.load (std::memory_order_relaxed))
            a.store (v, std::memory_order_relaxed);
    }
}

//==============================================================================
TapeEngine::TapeEngine()
{
    formatManager.registerBasicFormats();
    prefetchThread.startThread (juce::Thread::Priority::high);
    absToActive.fill (-1);

    for (int t = 0; t < kMaxTracks; ++t)
    {
        armed[(size_t) t] = false;
        trackPeak[(size_t) t] = 0.0f;
    }

    masterPeak[0] = masterPeak[1] = 0.0f;
    absToActiveOut.fill (-1);
    tapeRec = std::make_unique<std::array<tape::RecordChannel, kMaxTracks>>();
    tapePlay = std::make_unique<std::array<tape::PlaybackChannel, kMaxTracks>>();
    nrEnc = std::make_unique<std::array<nr::Channel, kMaxTracks>>();
    nrDec = std::make_unique<std::array<nr::Channel, kMaxTracks>>();
    rebuildRouting();
}

TapeEngine::~TapeEngine()
{
    stop();
    auto old = std::move (ownedGraph);
    auto oldB = std::move (ownedGraphB);
    graph.store (nullptr);
    standbyGraph.store (nullptr);
    retire (std::move (old));
    retire (std::move (oldB));
    auto oldRouting = std::move (ownedRouting);
    routing.store (nullptr);
    retire (std::move (oldRouting));
    readerCache.clear();
    prefetchThread.stopThread (2000);
}

//==============================================================================
void TapeEngine::setReel (Reel* s)
{
    stop();
    reel = s;
    position = 0;
    droppedTotal = 0;
    droppedBeforePass = 0;
    playbackUnderruns = 0;

    numTracks = s != nullptr ? s->numTracks : kDefaultTracks;
    route.setTracks (numTracks.load());

    for (int t = 0; t < kMaxTracks; ++t)
        armed[(size_t) t] = s != nullptr && t < s->numTracks && s->tracks[(size_t) t].armed;

    if (s != nullptr && ! juce::isPositiveAndBelow (s->activeMaster, (int) s->masters.size()))
        s->activeMaster = s->masters.empty() ? -1 : 0;
    masterArmedFlag   = s != nullptr && s->masterArmed && s->activeMaster >= 0;
    targetRate = currentRate = s != nullptr ? s->getSpeedRatio() : 1.0;
    windCancel();
    if (s != nullptr) s->loadCustomMachines();
    tapeStock = s != nullptr ? s->tapeStock : 0;
    machineA = s != nullptr ? s->machine : 0;
    nrSystemA = s != nullptr ? s->noiseReduction : 0;
    alignLevelA = s != nullptr ? s->alignLevel : 0;
    alignBiasA = s != nullptr ? s->alignBias : 3.0;
    ++alignVersion;
    oscHz = 0;
    for (int t = 0; t < kMaxTracks; ++t)
        nrModeA[(size_t) t] = s != nullptr && t < s->numTracks ? s->tracks[(size_t) t].nrMode : 0;
    apSession = false;
    cycleOn = s != nullptr && s->cycle;
    rehearseOn = s != nullptr && s->rehearse;
    masterMachineA = s != nullptr ? s->masterMachine : 0;
    reelIps = s != nullptr ? s->ips : 15.0;
    tapeReset = true;
    if (s != nullptr)
    {
        setTempo (s->tempoBpm, s->beatsPerBar, s->barOne);
        clickOn = s->clickOn;
        clickToMaster = s->clickToMaster;
        clickGain = (double) juce::Decibels::decibelsToGain (s->clickLevelDb);
        tcRate = s->tcRate;
        tcStart = s->tcStartSeconds;
        ltcGain = (double) juce::Decibels::decibelsToGain (s->ltcLevelDb);
    }
    else
    {
        setTempo (0.0, 4, 0.0);
        clickOn = false;
    }
    monitorMasterFlag = masterAlwaysTape.load() || (s != nullptr && s->monitorMaster);

    rebuildRouting();
    rebuildPlaybackGraph();
}

//==============================================================================
// Device

void TapeEngine::prepare (double sampleRate, int maxBlockSize,
                          const juce::BigInteger& activeInputs, const juce::StringArray& inNames,
                          const juce::BigInteger& activeOutputs, const juce::StringArray& outNames,
                          int inputLatency, int outputLatency)
{
    maxBlock = juce::jmax (16, maxBlockSize);
    trackBuffers.setSize (kMaxTracks, maxBlock);
    crosstalkBuffers.setSize (kMaxTracks, maxBlock);
    crosstalkLow.fill (0.0f);
    trackBuffers.clear();
    mixBus.setSize (2, maxBlock);
    mixBus.clear();
    returnBus.setSize (2, maxBlock);
    masterTapeBus.setSize (2, maxBlock);
    for (auto& d : returnsDelayLine)
        d.prepare ((int) juce::jmax (48000.0, sampleRate)); // up to 1 s of outboard / converter delay
    zeros.setSize (1, maxBlock);
    zeros.clear();

    vsMaxHalfSpan = SincKernel::halfSpan (1.0 / maxSpeedRatio);
    vsWeights.calloc ((size_t) vsChunk * (size_t) (2 * vsMaxHalfSpan));
    vsSpan.calloc ((size_t) std::ceil (vsChunk * maxSpeedRatio) + (size_t) (2 * vsMaxHalfSpan) + 16);
    pokeBuf.calloc ((size_t) std::ceil (vsChunk * maxSpeedRatio) + (size_t) (2 * vsMaxHalfSpan) + 16);
    vsOffset.calloc ((size_t) vsChunk);
    tapePosBuf.calloc ((size_t) vsChunk);
    tapeRecBuf.calloc ((size_t) juce::jmax (vsChunk, maxBlock));
    for (auto* b : { &flutterFast, &flutterScrape, &masterFast, &masterScrape }) b->calloc ((size_t) juce::jmax (vsChunk, maxBlock));
    nrBuf.calloc ((size_t) juce::jmax (vsChunk, maxBlock));
    oscBuf.calloc ((size_t) juce::jmax (vsChunk, maxBlock));
    oscMonBuf.calloc ((size_t) juce::jmax (vsChunk, maxBlock));
    spoolBuf.calloc ((size_t) juce::jmax (vsChunk, maxBlock));
    route.open (sampleRate, juce::jmax (vsChunk, maxBlock));
    rawRing.calloc ((size_t) kMaxTracks * (size_t) ringLen);
    ringValid = 0;
    fadeLen = juce::jmax (16, (int) (sampleRate * 0.010));
    tapeReset = true;
    clickBuf.setSize (2, maxBlock);
    clickBuf.clear();
    ltcEncoder.prepare (sampleRate);
    ltcDecoder.prepare (sampleRate);
    ltcDecoderCount = 0;
    static_assert (vsChunk <= NetReceiver::maxBlock, "network blocks");
    if (auto* net = netRx.load(); net != nullptr && ! netElsewhere.load())
        net->prepare (sampleRate);

    auto buildMap = [] (std::array<int, 256>& map, const juce::BigInteger& active)
    {
        map.fill (-1);
        int idx = 0;
        for (int ch = 0; ch < (int) map.size(); ++ch)
            if (active[ch])
                map[(size_t) ch] = idx++;
    };
    buildMap (absToActive, activeInputs);
    buildMap (absToActiveOut, activeOutputs);

    inputNames = inNames;
    outputNames = outNames;
    deviceSampleRate = sampleRate;
    blockSize = maxBlockSize;
    latencySamples = juce::jmax (0, inputLatency) + juce::jmax (0, outputLatency);
    deviceLost = false;
    deviceRunning = true;
}

void TapeEngine::release()
{
    deviceRunning = false;
}

void TapeEngine::audioDeviceAboutToStart (juce::AudioIODevice* device)
{
    prepare (device->getCurrentSampleRate(),
             device->getCurrentBufferSizeSamples(),
             device->getActiveInputChannels(),
             device->getInputChannelNames(),
             device->getActiveOutputChannels(),
             device->getOutputChannelNames(),
             device->getInputLatencyInSamples(),
             device->getOutputLatencyInSamples());
}

void TapeEngine::audioDeviceStopped()
{
    if (playing || recording)
        deviceLost = true;

    release();
}

void TapeEngine::audioDeviceError (const juce::String& errorMessage)
{
    {
        const juce::ScopedLock sl (deviceErrorLock);
        pendingDeviceError = errorMessage;
    }

    if (playing || recording)
        deviceLost = true;
}

void TapeEngine::audioDeviceIOCallbackWithContext (const float* const* in, int numIn,
                                                   float* const* out, int numOut,
                                                   int numSamples, const juce::AudioIODeviceCallbackContext&)
{
    process (in, numIn, out, numOut, numSamples);
}

//==============================================================================
// Audio thread

void TapeEngine::process (const float* const* inputs, int numInputs,
                          float* const* outputs, int numOutputs, int numSamples) noexcept
{
    numInputs  = juce::jlimit (0, 256, numInputs);
    numOutputs = juce::jlimit (0, 256, numOutputs);

    for (int o = 0; o < numOutputs; ++o)
        if (outputs[o] != nullptr)
            juce::FloatVectorOperations::clear (outputs[o], numSamples);

    if (maxBlock > 0)
    {
        std::array<const float*, 256> in {};
        std::array<float*, 256> out {};

        for (int done = 0; done < numSamples;)
        {
            int n = juce::jmin (maxBlock, vsChunk, numSamples - done);

            // Autolocator events (punch in / out, the loop jump) land on a block edge.
            if (playing.load (std::memory_order_relaxed))
            {
                const auto p = position.load (std::memory_order_relaxed);
                const double rate = juce::jmax (0.01, currentRate.load (std::memory_order_relaxed));
                auto clip = [&] (juce::int64 b)
                {
                    if (b > p)
                    {
                        const auto d = (juce::int64) std::ceil (((double) (b - p) - posFrac) / rate);
                        if (d > 0 && d < n) n = (int) d;
                    }
                };
                if (apSession.load (std::memory_order_relaxed))
                {
                    if (pendingPass.load (std::memory_order_relaxed) != nullptr) clip (apInB.load (std::memory_order_relaxed));
                    if (recording.load (std::memory_order_relaxed))              clip (apOutB.load (std::memory_order_relaxed));
                }
                if (cycleOn.load (std::memory_order_relaxed)) clip (loopE.load (std::memory_order_relaxed));
            }

            for (int i = 0; i < numInputs; ++i)  in[(size_t) i]  = inputs[i]  != nullptr ? inputs[i]  + done : nullptr;
            for (int o = 0; o < numOutputs; ++o) out[(size_t) o] = outputs[o] != nullptr ? outputs[o] + done : nullptr;

            processBlock (in.data(), numInputs, out.data(), numOutputs, n);
            done += n;
        }
    }

    callbackCount.fetch_add (1);
}

bool TapeEngine::readTapeSpan (const std::vector<Segment>& segs, juce::int64 start, int len, float* dest) noexcept
{
    bool any = false;
    const auto end = start + len;

    for (const auto& seg : segs)
    {
        if (seg.end <= start)    continue;
        if (seg.start >= end)    break;

        if (! any)
        {
            juce::FloatVectorOperations::clear (dest, len);
            any = true;
        }

        const auto s0 = juce::jmax (seg.start, start);
        const auto s1 = juce::jmin (seg.end, end);
        float* d = dest + (s0 - start);
        if (! seg.reader->read (&d, 1, seg.fileStart + (s0 - seg.start), (int) (s1 - s0)))
            playbackUnderruns.fetch_add (1, std::memory_order_relaxed);
    }

    return any;
}

void TapeEngine::processBlock (const float* const* inputs, int numInputs,
                               float* const* outputs, int numOutputs, int n) noexcept
{
    // Chase: a roll scheduled for an exact device sample (the timecode will be here then)
    if (const auto ps = pendingStart.load (std::memory_order_relaxed); ps >= 0 && ! playing.load() && deviceClock + n > ps)
    {
        pendingStart = -1;
        playing = true;
    }

    // Autolocator: punch in / out exactly at the points (transport time = tape + latency)
    if (playing.load() && apSession.load (std::memory_order_relaxed) && ! reverseA.load (std::memory_order_relaxed)
        && currentRate.load (std::memory_order_relaxed) > 0.0)
    {
        const auto p = position.load();
        if (pendingPass.load() != nullptr && p >= apInB.load() && p < apOutB.load())
            if (auto* pp = pendingPass.exchange (nullptr))
            {
                pass.store (pp);
                recording = true;
                fadeOutLeft = 0;
                fadeOutActive = false;
            }
        if (recording.load() && ! fadeOutActive && p >= apOutB.load())
            fadeOutReq = true;
    }
    if (fadeOutReq.exchange (false) && recording.load() && ! fadeOutActive)
    {
        auto* cp = pass.load();
        if (cp != nullptr && cp->mode.load() == 1 && ! cp->reverse && playing.load())
        {
            fadeOutActive = true;
            fadeOutLeft = fadeLen;
        }
        else
        {
            recording = false;          // varispeed pass: a straight cut
            passEnded = true;
        }
    }

    const bool isRolling = playing.load();
    const bool isRec     = isRolling && recording.load();
    auto* g  = graph.load();
    auto* rp = isRec ? pass.load() : nullptr;
    auto pos = position.load();

    //--------------------------------------------------------------------------
    // Tape speed. The motor glides to a new speed (~80 ms) while playing;
    // while recording it is held exactly where the pass began.
    // Chasing timecode: the speed follows the timecode (held steady while recording).
    const bool chasing = chaseSource.load (std::memory_order_relaxed) != 0 && chaseRolling.load (std::memory_order_relaxed);
    if (chasing && isRolling && obsDev.load (std::memory_order_relaxed) >= 0)
    {
        const double sr = juce::jmax (1000.0, deviceSampleRate.load (std::memory_order_relaxed));
        const double err = chaseTarget (deviceClock) - ((double) pos + posFrac);
        chaseErrMs.store (err / sr * 1000.0, std::memory_order_relaxed);
        if (pass.load() == nullptr)
        {
            // gentle: closes the gap over ~4 s, never more than 1 %
            if (std::abs (err) > 0.0005 * sr)      chaseRate = 1.0 + juce::jlimit (-0.01, 0.01, err / (4.0 * sr));
            else if (std::abs (err) < 0.0001 * sr) chaseRate = 1.0;
        }
        chaseLocked.store (std::abs (err) < 0.001 * sr, std::memory_order_relaxed);
    }
    else
    {
        chaseRate = 1.0;
    }

    // Reverse play: the same speed, the other way (the motor glides through zero as it turns round)
    const bool reversing = reverseA.load (std::memory_order_relaxed);
    const double target = chasing ? chaseRate : targetRate.load (std::memory_order_relaxed) * (reversing ? -1.0 : 1.0);
    double r0 = currentRate.load (std::memory_order_relaxed), r1 = target;

    if (! isRolling)
    {
        posFrac = 0.0;      // parked on a whole sample
        r0 = r1 = target;
    }
    else if (rp != nullptr)
    {
        r0 = r1 = rp->rate;
    }
    else if (r0 != target)
    {
        const double sr = juce::jmax (1000.0, deviceSampleRate.load (std::memory_order_relaxed));
        r1 = target + (r0 - target) * std::exp (-(double) n / (0.08 * sr));
        if (std::abs (r1 - target) < 1.0e-9 * std::abs (target))
            r1 = target;
    }
    // Turning round from reverse: settle onto the speed (then back onto whole samples, below)
    if (isRolling && rp == nullptr && ! reversing && reverseHold > 0 && r1 > 0.0
        && std::abs (r1 - target) < 2.0e-3 * std::abs (target))
        r1 = target;
    const bool atSpeed = r1 == target;
    currentRate.store (r1, std::memory_order_relaxed);

    // Tape: the stock's settings for the speed the tape is really running at,
    // and transport wow & flutter while playing back (held steady while recording).
    const int stockNow = tapeStock.load (std::memory_order_relaxed);
    // a digital recorder (ADAT, DA-88) has no tape: just its word length, whatever stock is on the reel
    const int digitalBits = tape::multitrackMachine (machineA.load (std::memory_order_relaxed)).digitalBits;
    const bool tapeOn = stockNow != 0 && machineA.load (std::memory_order_relaxed) != tape::noMultitrackMachine && digitalBits == 0;   // no machine: bit-perfect
    if (tapeReset.exchange (false))
    {
        for (int t = 0; t < kMaxTracks; ++t)
        {
            (*tapeRec)[(size_t) t].reset (0x1234567u + (uint32_t) t * 7919u);
            (*tapePlay)[(size_t) t].reset (0x7654321u + (uint32_t) t * 104729u);
            (*nrEnc)[(size_t) t].reset();
            (*nrDec)[(size_t) t].reset();
            nrDecLive[(size_t) t] = false;
        }
        tapeSharedStock = -1;
    }
    // Noise reduction: the reel's system (and the master's) at the device rate
    const int nrSys = nrSystemA.load (std::memory_order_relaxed);
    const int mNr = masterNrA.load (std::memory_order_relaxed);
    {
        const double sr = juce::jmax (1000.0, deviceSampleRate.load (std::memory_order_relaxed));
        if (nrSys != nrSettings.system || sr != nrSettings.sr)
            nrSettings.set (nrSys, sr);
        if (mNr != masterNrSettings.system || sr != masterNrSettings.sr)
            masterNrSettings.set (mNr, sr);
    }

    // Line-up oscillator: a sine at 0 VU (-18 dBFS rms) into every track
    const int osc = oscHz.load (std::memory_order_relaxed);
    if (osc > 0)
    {
        const double sr = juce::jmax (1000.0, deviceSampleRate.load (std::memory_order_relaxed));
        const double inc = juce::MathConstants<double>::twoPi * (double) osc / sr;
        for (int k = 0; k < n; ++k)
        {
            oscBuf[k] = (float) (0.17783 * std::sin (oscPhase));
            oscPhase += inc;
        }
        oscPhase = std::fmod (oscPhase, juce::MathConstants<double>::twoPi);
    }
    if (tapeOn)
    {
        const double sr = juce::jmax (1000.0, deviceSampleRate.load (std::memory_order_relaxed));
        const double ips = reelIps.load (std::memory_order_relaxed) * juce::jmax (0.05, std::abs (isRolling ? r1 : targetRate.load (std::memory_order_relaxed)));
        const int mach = machineA.load (std::memory_order_relaxed);
        const int customNow = mach == tape::customMachine ? tape::customSlot (false).version.load (std::memory_order_relaxed) : -1;
        const int key = stockNow * 64 + mach + 4096 * (alignVersion.load (std::memory_order_relaxed) & 0xffff);
        if (key != tapeSharedStock || customNow != customSeen || std::abs (ips - tapeSharedIps) > 0.003 * ips || tapeShared.sr != sr)
        {
            const auto st = (tape::Stock) stockNow;
            tapeShared.set (st, ips, sr, tape::multitrackMachine (mach),
                            (double) (alignLevelA.load (std::memory_order_relaxed) - tape::recommendedLevel (st)),
                            alignBiasA.load (std::memory_order_relaxed) - tape::recommendedBias (st));
            tapeSharedStock = key;
            tapeSharedIps = ips;
            customSeen = customNow;
        }
        // The transport's wow and flutter. Playing back, it moves the transport itself; recording, the
        // transport stays on whole samples (so tracks stay aligned) and the record heads print it.
        flutterOn = isRolling && n <= juce::jmax (vsChunk, maxBlock);
        if (flutterOn)
        {
            const double w1 = flutter.next (ips, sr, n, tape::multitrackMachine (mach).wowFlutter, flutterFast.get(), flutterScrape.get());
            if (rp == nullptr)
            {
                r0 *= wfPrev;
                r1 *= w1;
                wfPrev = w1;
            }
            else
                wfPrev = 1.0;
        }
        else
            wfPrev = 1.0;
    }
    else
    {
        wfPrev = 1.0;
        flutterOn = false;
    }

    // The 2-track master: its own tape and machine
    const int mStock = masterStockA.load (std::memory_order_relaxed);
    const bool masterTapeOn = mStock != 0 && masterMachineA.load (std::memory_order_relaxed) != tape::noMasterMachine;
    masterFlutterOn = false;
    if (masterTapeOn)
    {
        const double sr = juce::jmax (1000.0, deviceSampleRate.load (std::memory_order_relaxed));
        const double ips = reelIps.load (std::memory_order_relaxed) * juce::jmax (0.05, std::abs (isRolling ? r1 : targetRate.load (std::memory_order_relaxed)));
        const int mMach = masterMachineA.load (std::memory_order_relaxed);
        const int key = mStock * 64 + mMach;
        const int customNow = mMach == tape::customMachine ? tape::customSlot (true).version.load (std::memory_order_relaxed) : -1;
        if (key != masterSharedKey || customNow != customMasterSeen || std::abs (ips - masterShared.ips) > 0.003 * ips || masterShared.sr != sr)
        {
            if (masterSharedKey < 0)
                for (int side = 0; side < 2; ++side) { masterRec[(size_t) side].reset (0x2468ACEu + (uint32_t) side); masterPlay[(size_t) side].reset (0x13579BDu + (uint32_t) side); }
            masterShared.set ((tape::Stock) mStock, ips, sr, tape::masterMachine (mMach));
            masterSharedKey = key;
            customMasterSeen = customNow;
        }
        // (the 2-track's own transport: its flutter is printed as the mix goes down, and its scrape is heard off its tape)
        masterFlutterOn = isRolling && n <= juce::jmax (vsChunk, maxBlock);
        if (masterFlutterOn)
            masterFlutter.next (ips, sr, n, tape::masterMachine (mMach).wowFlutter, masterFast.get(), masterScrape.get());
    }
    else
        masterSharedKey = -1;

    // First block of a record pass: decide how it goes to tape.
    if (rp != nullptr && rp->mode.load (std::memory_order_relaxed) == 0)
    {
        for (int t = 0; t < kMaxTracks; ++t)
            if (rp->streams[(size_t) t] != nullptr)
            {
                (*tapeRec)[(size_t) t].reset (0x1234567u + (uint32_t) t * 7919u);   // a fresh pass starts clean
                (*nrEnc)[(size_t) t].reset();
            }
        for (int side = 0; side < 2; ++side)
        {
            masterRec[(size_t) side].reset (0x2468ACEu + (uint32_t) side);
            masterEnc[(size_t) side].reset();
        }
        if (rp->reverse)
        {
            // backwards at speed, on whole samples: each sample is heard `latency` later,
            // when the tape has run on (back) past where it belongs
            posFrac = 0.0;
            rp->trackStart.store (pos + rp->latency);
            rp->masterStart.store (pos + rp->masterLatency);
            rp->mode.store (1);
            fadeInLeft = 0;
            fadeOutActive = false;
        }
        else if (rp->rate == 1.0 && posFrac == 0.0)
        {
            rp->trackStart.store (pos - rp->latency);
            rp->masterStart.store (pos - rp->masterLatency);
            rp->mode.store (1);
            fadeInLeft = rp->crossfade ? fadeLen : 0;      // punch in on a rolling tape: crossfade from what's on it
            fadeOutActive = false;
        }
        else
        {
            const double p0 = (double) pos + posFrac;
            rp->trackRs.start (p0, rp->latency);
            rp->masterRs.start (p0, rp->masterLatency);
            rp->trackStart.store (rp->trackRs.firstTapeSample());
            rp->masterStart.store (rp->masterRs.firstTapeSample());
            rp->mode.store (2);
        }
    }
    const bool resampledRec = rp != nullptr && rp->mode.load (std::memory_order_relaxed) == 2;

    // Varispeed playback: read positions and interpolation weights for this block,
    // shared by every track.
    const bool vs = isRolling && ! (r0 == 1.0 && r1 == 1.0 && posFrac == 0.0);
    int vsTaps = 0, vsSpanLen = 0;
    juce::int64 vsLo = 0;
    double endFrac = posFrac + (double) n;

    if (vs)
    {
        const auto& kernel = SincKernel::get();
        const double rmax = juce::jmax (std::abs (r0), std::abs (r1), 1.0e-3);
        const double scale = juce::jmin (1.0, 1.0 / rmax);
        const int hs = juce::jmin (vsMaxHalfSpan, SincKernel::halfSpan (scale));
        vsTaps = 2 * hs;

        double f = posFrac;          // tape position relative to `pos` (it runs down when reversing)
        int lo = 0, hi = 0;
        for (int k = 0; k < n; ++k)
        {
            const double fl = std::floor (f);
            const auto first = (juce::int64) fl - hs + 1;
            vsOffset[k] = (int) first;
            lo = k == 0 ? (int) first : juce::jmin (lo, (int) first);
            hi = k == 0 ? (int) first : juce::jmax (hi, (int) first);
            kernel.weights (f - fl, scale, hs, vsWeights + (size_t) k * (size_t) vsTaps);
            f += r0 + (r1 - r0) * ((double) k + 0.5) / (double) n;
        }
        for (int k = 0; k < n; ++k) vsOffset[k] -= lo;
        endFrac = f;
        vsSpanLen = hi - lo + vsTaps;
        vsLo = pos + lo;
    }

    // Reverse play reads from the feeder (it holds the tape behind us), and for a moment after
    // turning forwards again, while the normal readers catch up (they're pointed there meanwhile).
    if (! isRolling) reverseHold = 0;
    if (isRolling && (reversing || r0 < 0.0 || r1 < 0.0))
        reverseHold = (int) (0.4 * juce::jmax (1000.0, deviceSampleRate.load (std::memory_order_relaxed)));
    const bool fromFeeder = isRolling && reverseHold > 0;
    if (fromFeeder) reverseFeed.setPosition (pos);
    bool pokeMissed = false;      // a normal reader not loaded there yet: stay on the feeder
    auto span = [&] (const std::vector<Segment>& segs, int ch, juce::int64 start, int len, float* dest) -> bool
    {
        if (! fromFeeder) return readTapeSpan (segs, start, len, dest);
        if (! reversing && ! segs.empty())                   // (point the normal readers here: forwards next)
            for (const auto& seg : segs)
                if (start >= seg.start && start + len <= seg.end)
                {
                    float* pb = pokeBuf.get();
                    if (! seg.reader->read (&pb, 1, seg.fileStart + (start - seg.start), len)) pokeMissed = true;
                }
        return reverseFeed.read (ch, start, len, dest);
    };
    auto readTape = [&] (const std::vector<Segment>& segs, int ch, float* dest) -> bool
    {
        if (! vs)
            return span (segs, ch, pos, n, dest);

        if (! span (segs, ch, vsLo, vsSpanLen, vsSpan))
            return false;
        for (int k = 0; k < n; ++k)
            dest[k] = dotProduct (vsWeights + (size_t) k * (size_t) vsTaps, vsSpan + vsOffset[k], vsTaps);
        return true;
    };

    // Tape position of every sample in this block (for the click and LTC)
    if (isRolling)
    {
        double f = posFrac;
        for (int k = 0; k < n; ++k)
        {
            tapePosBuf[k] = (double) pos + f;
            f += r0 + (r1 - r0) * ((double) k + 0.5) / (double) n;
        }
    }

    // Published for MTC out and for chase timing
    pubClock.store (deviceClock, std::memory_order_relaxed);
    pubMs.store (juce::Time::getMillisecondCounterHiRes(), std::memory_order_relaxed);
    pubTapePos.store ((double) pos + posFrac, std::memory_order_relaxed);
    pubRate.store (isRolling ? r0 : 0.0, std::memory_order_relaxed);
    pubRolling.store (isRolling, std::memory_order_relaxed);

    //--------------------------------------------------------------------------
    float* mixL = mixBus.getWritePointer (0);
    float* mixR = mixBus.getWritePointer (1);
    juce::FloatVectorOperations::clear (mixL, n);
    juce::FloatVectorOperations::clear (mixR, n);

    auto* net = netRx.load (std::memory_order_relaxed);
    if (net != nullptr)
    {
        if (! netElsewhere.load (std::memory_order_relaxed))
            net->process (n);

        // Hawthorne Sync: where an input sample at the start of this block is recorded on
        // tape (latency compensation included: input sample u lands at P0 + rate * (u - RT)).
        const double rate = isRolling ? (rp != nullptr ? rp->rate : 0.5 * (r0 + r1)) : 0.0;
        const double tapeAtStart = (double) pos + posFrac - (isRolling ? r0 * (double) getRoundTrip() : 0.0);
        const int flags = (isRolling ? hawthorne::net::TapeSync::rolling : 0) | (isRec ? hawthorne::net::TapeSync::recording : 0)
                        | (g != nullptr ? hawthorne::net::TapeSync::reelLoaded : 0);
        net->publishTape (tapeAtStart, rate, flags);
        if (onTapeSync) onTapeSync (tapeAtStart, rate, flags);       // (MELVILLE's transport)
    }

    route.beginBlock (n);      // Hawthorne Route: what another program is playing into the driver

    auto inputFor = [&] (int absCh) -> const float*
    {
        if (route::isRouteInput (absCh))
            return route.channel (route::channelOf (absCh));

        if (NetReceiver::isNetworkInput (absCh))
            return net != nullptr ? net->getChannel (NetReceiver::slotOf (absCh), NetReceiver::channelOf (absCh)) : nullptr;

        const int a = juce::isPositiveAndBelow (absCh, (int) absToActive.size()) ? absToActive[(size_t) absCh] : -1;
        return juce::isPositiveAndBelow (a, numInputs) ? inputs[a] : nullptr;
    };

    // Adds a signal to every device output set in a mask.
    auto sendToOutputs = [&] (const float* sig, const std::vector<int>& chans)
    {
        for (auto ch : chans)
        {
            const int a = juce::isPositiveAndBelow (ch, (int) absToActiveOut.size()) ? absToActiveOut[(size_t) ch] : -1;
            if (juce::isPositiveAndBelow (a, numOutputs) && outputs[a] != nullptr)
                juce::FloatVectorOperations::add (outputs[a], sig, n);
        }
    };

    auto* rt = routing.load();
    const int nt = numTracks.load();

    // Punch crossfades: what's on the tape under a punch, from the raw tape just
    // read (a ring, one per track), mixed with the new recording for 10 ms.
    const bool ringOk = isRolling && ! vs;
    if (! ringOk || pos != ringNextPos) ringValid = 0;
    const bool fading = rp != nullptr && ! resampledRec && (fadeInLeft > 0 || fadeOutActive);
    if (resampledRec) { fadeInLeft = 0; }
    const int pushCount = (rp != nullptr && fadeOutActive && ! resampledRec) ? juce::jlimit (0, n, fadeOutLeft) : n;
    const bool rehearsing = isRolling && apSession.load (std::memory_order_relaxed) && rehearseOn.load (std::memory_order_relaxed)
                            && pos >= apInB.load (std::memory_order_relaxed) && pos < apOutB.load (std::memory_order_relaxed);

    // Lifter defeat: while the tape spools, each track's repro head hears it (the chatter),
    // so it goes through the track: its meter, the mix, the master and the outputs.
    const bool spoolOn = ! isRolling
        && spool.beginBlock (n, lifterDefeat.load (std::memory_order_relaxed) && windActiveA.load (std::memory_order_relaxed),
                             windPosA.load (std::memory_order_relaxed), windVelA.load (std::memory_order_relaxed),
                             juce::jmax (1000.0, deviceSampleRate.load (std::memory_order_relaxed)));

    // --- Playback from tape, every track first (a punch crossfades against it, and each head
    //     picks up a little of its neighbours). Tape is read even under a recording track so its
    //     reader stays warm for a seamless punch-out.
    std::array<bool, kMaxTracks> tapeHere {};
    for (int t = 0; t < nt; ++t)
        tapeHere[(size_t) t] = isRolling && g != nullptr && readTape (g->tracks[(size_t) t], t, trackBuffers.getWritePointer (t));

    // Crosstalk: the neighbours' tape, off this track's head, before its playback amplifier - quiet
    // (about -50 dB on 24 tracks), more so at low frequencies (fringing). Only off a real machine.
    float xtGain = 0.0f, xtLowA = 0.0f, xtLowLift = 0.0f;
    if (tapeOn && nt > 1 && isRolling && g != nullptr)
    {
        const double sr = juce::jmax (1000.0, deviceSampleRate.load (std::memory_order_relaxed));
        xtGain = (float) juce::Decibels::decibelsToGain (tape::crosstalkDb (nt, tape::multitrackMachine (machineA.load (std::memory_order_relaxed))));
        xtLowA = (float) (1.0 - std::exp (-juce::MathConstants<double>::twoPi * tape::crosstalkLowHz (tapeShared.ips) / sr));
        xtLowLift = (float) (juce::Decibels::decibelsToGain (tape::crosstalkLowBoostDb) - 1.0);
        for (int t = 0; t < nt; ++t)
        {
            float* x = crosstalkBuffers.getWritePointer (t);
            juce::FloatVectorOperations::clear (x, n);
            for (int nb : { t - 1, t + 1 })
                if (juce::isPositiveAndBelow (nb, nt) && tapeHere[(size_t) nb])
                    juce::FloatVectorOperations::add (x, trackBuffers.getReadPointer (nb), n);
        }
    }

    for (int t = 0; t < nt; ++t)
    {
        const float* src = osc > 0 ? oscBuf.get() : (rt != nullptr ? inputFor (rt->input[(size_t) t]) : nullptr);
        const bool isArmed = armed[(size_t) t].load (std::memory_order_relaxed);

        float* tb = trackBuffers.getWritePointer (t);
        const bool hasTape = tapeHere[(size_t) t];
        float* ring = rawRing != nullptr ? rawRing.get() + (size_t) t * (size_t) ringLen : nullptr;
        if (ringOk && ring != nullptr)
            for (int k = 0; k < n; ++k)
                ring[(ringWrite + k) & (ringLen - 1)] = hasTape ? tb[k] : 0.0f;

        // --- Record: push every armed track, silence if its input vanished,
        //     so every take stays exactly the length of the pass.
        if (rp != nullptr)
            if (auto* stream = rp->streams[(size_t) t].get())
            {
                const float* toTape = src != nullptr ? src : zeros.getReadPointer (0);
                const float* recIn = src;
                if (nrSys != nr::none && osc == 0 && nr::encodes (nrModeA[(size_t) t].load (std::memory_order_relaxed)))
                {
                    // the noise reduction's encoder, before the tape
                    (*nrEnc)[(size_t) t].encode (nrSettings, src, nrBuf.get(), n);
                    toTape = recIn = nrBuf.get();
                }
                if (tapeOn)
                {
                    // the tape's record side, printed into the file
                    (*tapeRec)[(size_t) t].process (tapeShared, recIn, tapeRecBuf.get(), n, flutterOn ? flutterFast.get() : nullptr);
                    toTape = tapeRecBuf.get();
                }
                else if (digitalBits > 0 && recIn != nullptr)
                {
                    // a digital recorder: the converters' word length (with their own noise as dither)
                    float* x = tapeRecBuf.get();
                    const float q = (float) (1 << (digitalBits - 1));
                    for (int k = 0; k < n; ++k)
                    {
                        ditherSeed = ditherSeed * 1664525u + 1013904223u;
                        const float d = ((float) (ditherSeed >> 8) / 16777216.0f - 0.5f) / q;
                        x[k] = std::round ((juce::jlimit (-1.0f, 1.0f, recIn[k]) + d) * q) / q;
                    }
                    toTape = x;
                }
                if (fading && ring != nullptr)
                {
                    float* x = tapeRecBuf.get();
                    if (toTape != x) juce::FloatVectorOperations::copy (x, toTape, n);
                    const int lat = rp->latency;
                    for (int k = 0; k < pushCount; ++k)
                    {
                        // progress of the new recording: 0 -> 1 (in), 1 -> 0 (out)
                        double w = 1.0;
                        if (fadeInLeft > 0)  w = juce::jlimit (0.0, 1.0, (double) (fadeLen - fadeInLeft + k) / fadeLen);
                        if (fadeOutActive)   w = juce::jlimit (0.0, 1.0, (double) (fadeOutLeft - k) / fadeLen);
                        w = std::sin (0.5 * juce::MathConstants<double>::pi * w);
                        w *= w;
                        const bool oldOk = ringValid + k >= (juce::int64) lat && lat < ringLen - n;
                        const float old = oldOk ? ring[(ringWrite + k - lat) & (ringLen - 1)] : 0.0f;
                        x[k] = (float) (w * x[k] + (1.0 - w) * old);
                    }
                    toTape = x;
                }
                if (resampledRec) rp->trackRs.push (rp->rsChannel[(size_t) t], toTape, n);
                else if (pushCount > 0) stream->push (toTape, pushCount);
            }

        if (hasTape && tapeOn && xtGain > 0.0f)
        {
            // the neighbours, picked up by this track's head
            const float* x = crosstalkBuffers.getReadPointer (t);
            float lp = crosstalkLow[(size_t) t];
            for (int k = 0; k < n; ++k)
            {
                lp += (x[k] - lp) * xtLowA;
                tb[k] += xtGain * (x[k] + xtLowLift * lp);
            }
            crosstalkLow[(size_t) t] = lp;
        }
        if (hasTape && tapeOn)
            (*tapePlay)[(size_t) t].process (tapeShared, tb, n, flutterOn ? flutterScrape.get() : nullptr);      // repro head: bump, top, hiss
        if (hasTape && nrSys != nr::none && nr::decodes (nrModeA[(size_t) t].load (std::memory_order_relaxed)))
        {
            if (! nrDecLive[(size_t) t]) (*nrDec)[(size_t) t].reset();
            (*nrDec)[(size_t) t].decode (nrSettings, tb, n);           // the decoder, after the tape (and its hiss)
            nrDecLive[(size_t) t] = true;
        }
        else
            nrDecLive[(size_t) t] = false;

        // --- Tape-style auto input: armed tracks hear the input when stopped or
        //     recording (or rehearsing a punch), and hear tape when just playing back.
        const bool spoolHeard = spoolOn && spool.renderTrack (t, tb, n);
        const bool hearInput = isArmed && (inputMonitor.load (std::memory_order_relaxed) || ! isRolling || isRec || rehearsing);
        const float* mon = hearInput ? src : ((hasTape || spoolHeard) ? tb : nullptr);
        if (osc > 0 && ! (rp != nullptr && rp->streams[(size_t) t] != nullptr))
        {
            // line-up: the tone off the repro head (through the tape and its alignment)
            float* m = oscMonBuf.get();
            if (tapeOn)
            {
                (*tapeRec)[(size_t) t].process (tapeShared, oscBuf.get(), m, n);
                (*tapePlay)[(size_t) t].process (tapeShared, m, n);
            }
            else
                juce::FloatVectorOperations::copy (m, oscBuf.get(), n);
            mon = m;
        }

        trackEnergy[(size_t) t].add (mon, n);
        if (mon != nullptr && t < route::trackChannels) route.send (t, mon, n);     // Hawthorne Route: the track, back to the other program

        if (mon != nullptr)
        {
            raisePeak (trackPeak[(size_t) t], peakOf (mon, n));

            if (rt != nullptr && rt->toMix[(size_t) t])
            {
                juce::FloatVectorOperations::add (mixL, mon, n);
                juce::FloatVectorOperations::add (mixR, mon, n);
            }

            if (rt != nullptr)
                sendToOutputs (mon, rt->outputs[(size_t) t]);
        }
    }

    if (ringOk)
    {
        ringWrite = (ringWrite + n) & (ringLen - 1);
        ringValid = juce::jmin ((juce::int64) ringLen, ringValid + n);
    }
    if (rp != nullptr && ! resampledRec)
        fadeInLeft = juce::jmax (0, fadeInLeft - n);

    if (resampledRec)
    {
        const int count = rp->trackRs.produce (n);
        if (count > 0)
            for (int t = 0; t < nt; ++t)
                if (auto* stream = rp->streams[(size_t) t].get())
                    stream->push (rp->trackRs.output (rp->rsChannel[(size_t) t]), count);
    }

    // --- Master bus
    //  1. internal mix of the tracks (in step with the tape)
    //  2. + patched-in returns. They come back one round trip late, so the
    //     internal mix is delayed by that much to meet them.
    //  3. recorded to the master with the total lag taken off, so it lands
    //     sample-aligned with the tracks.
    const int roundTrip = getRoundTrip();
    const bool recMaster = rp != nullptr && rp->masterStreams[0] != nullptr;
    // TAPE (the 2-track's repro): only what's on the master tape - nothing when no master is loaded,
    // the tape's stopped or past what's recorded, as a machine with no tape on it. While a mix is going
    // down, what's being printed (through the 2-track's playback stage; no head delay). INPUT: the mix.
    const bool monitorTape = monitorMasterFlag.load (std::memory_order_relaxed);

    std::array<const float*, 2> masterOutSig { nullptr, nullptr };
    for (int side = 0; side < 2; ++side)
    {
        float* bus = side == 0 ? mixL : mixR;

        if (rt != nullptr && rt->hasReturns)
        {
            returnsDelayLine[(size_t) side].process (bus, n, roundTrip);
            for (auto ch : rt->masterIn[(size_t) side])
                if (auto* in = inputFor (ch))
                    juce::FloatVectorOperations::add (bus, in, n);
        }


        if (recMaster)
        {
            const float* toTape = bus;
            if (mNr != nr::none)
            {
                // the 2-track's noise reduction, encoding
                masterEnc[(size_t) side].encode (masterNrSettings, bus, nrBuf.get(), n);
                toTape = nrBuf.get();
            }
            if (masterTapeOn)
            {
                // the 2-track's record side, printed onto the master tape
                masterRec[(size_t) side].process (masterShared, toTape, tapeRecBuf.get(), n, masterFlutterOn ? masterFast.get() : nullptr);
                toTape = tapeRecBuf.get();
            }
            if (resampledRec)       rp->masterRs.push (side, toTape, n);
            else if (pushCount > 0) rp->masterStreams[(size_t) side]->push (toTape, pushCount);
            if (monitorTape)
                juce::FloatVectorOperations::copy (masterTapeBus.getWritePointer (side), toTape, n);   // (heard off tape, below)
        }

        // Master tape playback
        const float* outSig = bus;
        if (monitorTape)
        {
            float* tb = masterTapeBus.getWritePointer (side);
            const bool printing = recMaster;
            const bool tapeHeard = ! printing && isRolling && g != nullptr && ! g->master[(size_t) side].empty()
                                   && readTape (g->master[(size_t) side], kMaxTracks + side, tb);
            // spooling with the lifters defeated: the 2-track's own tape chatters past its head, too
            const bool spoolHeard = ! printing && ! tapeHeard && spoolOn && spool.renderTrack (nt + side, tb, n);
            if (! printing && ! tapeHeard && ! spoolHeard)
            {
                juce::FloatVectorOperations::clear (tb, n);      // no tape here: silence
                masterDecLive[(size_t) side] = false;
            }
            else
            {
                if (masterTapeOn)
                    masterPlay[(size_t) side].process (masterShared, tb, n, masterFlutterOn ? masterScrape.get() : nullptr);   // 2-track repro head
                if (mNr != nr::none)
                {
                    if (! masterDecLive[(size_t) side]) masterDec[(size_t) side].reset();
                    masterDec[(size_t) side].decode (masterNrSettings, tb, n);
                    masterDecLive[(size_t) side] = true;
                }
            }
            outSig = tb;
        }
        else
            masterDecLive[(size_t) side] = false;

        raisePeak (masterPeak[(size_t) side], peakOf (outSig, n));
        masterEnergy[(size_t) side].add (outSig, n);
        if (rt != nullptr)
            sendToOutputs (outSig, rt->masterOut[(size_t) side]);
        masterOutSig[(size_t) side] = outSig;
    }

    if (spoolOn) spool.endBlock();      // (after the 2-track: its chatter comes from the same overview)

    if (recMaster && resampledRec)
    {
        const int count = rp->masterRs.produce (n);
        if (count > 0)
            for (int side = 0; side < 2; ++side)
                rp->masterStreams[(size_t) side]->push (rp->masterRs.output (side), count);
    }

    // --- Click: on every beat of the reel's tempo, following the tape (and its speed)
    const double spb = tempoSpb.load (std::memory_order_relaxed);
    if (rt != nullptr && clickOn.load (std::memory_order_relaxed) && spb > 0.0 && ! clockElsewhere.load (std::memory_order_relaxed))
    {
        float* cb = clickBuf.getWritePointer (0);
        juce::FloatVectorOperations::clear (cb, n);
        const double sr = juce::jmax (1000.0, deviceSampleRate.load (std::memory_order_relaxed));
        const double barOne = tempoBarOne.load (std::memory_order_relaxed);
        const int bpb = juce::jmax (1, tempoBpb.load (std::memory_order_relaxed));
        const float gain = (float) clickGain.load (std::memory_order_relaxed);
        // The click is "on the tape": its pitch and length follow the tape speed (varispeed).
        const double speed = isRolling ? juce::jlimit (0.25, 4.0, std::abs (currentRate.load (std::memory_order_relaxed))) : 1.0;
        const double decay = std::exp (-speed / (0.012 * sr));

        for (int k = 0; k < n; ++k)
        {
            if (isRolling)
            {
                const double beats = (tapePosBuf[k] - barOne) / spb;
                const auto b = (juce::int64) std::floor (beats);
                if (! clickWasRolling)
                {
                    clickLastBeat = (juce::int64) std::ceil (beats - 1.0e-9) - 1;   // a start exactly on a beat clicks
                    clickWasRolling = true;
                }
                if (b != clickLastBeat)          // a beat crossed (either way: the tape may be running backwards)
                {
                    const auto beat = juce::jmax (b, clickLastBeat);
                    const bool accent = ((beat % bpb) + bpb) % bpb == 0;
                    clickFreq = accent ? 1760.0 : 1175.0;
                    clickPhase = 0.0;
                    clickEnv = accent ? 1.0 : 0.7;
                }
                clickLastBeat = b;
            }

            if (clickEnv > 1.0e-4)
            {
                cb[k] = gain * (float) (clickEnv * std::sin (clickPhase));
                clickPhase += juce::MathConstants<double>::twoPi * clickFreq * speed / sr;
                clickEnv *= decay;
            }
        }
        if (! isRolling) clickWasRolling = false;
        sendToOutputs (cb, rt->clickOut);
        // Never to tape: the click only ever goes to device outputs, after the
        // tracks and master have been recorded. Not into the master outs if they
        // come back in as master returns (it would be recorded from there).
        if (clickToMaster.load (std::memory_order_relaxed) && ! rt->hasReturns)
            for (int side = 0; side < 2; ++side)              // option: also in the master outs (monitor only, never recorded)
                sendToOutputs (cb, rt->masterOut[(size_t) side]);
    }
    else
    {
        clickWasRolling = false;
        clickEnv = 0.0;
    }

    // --- LTC out: timecode of the tape position, while it rolls (to its outputs, and on
    //     Hawthorne Route's LTC channel)
    const bool ltcToRoute = route.wantsOutput();
    if (rt != nullptr && (! rt->ltcOut.empty() || ltcToRoute) && ! clockElsewhere.load (std::memory_order_relaxed))
    {
        float* lb = clickBuf.getWritePointer (1);
        if (isRolling)
        {
            const auto rate = (timecode::Rate) tcRate.load (std::memory_order_relaxed);
            const float gain = (float) ltcGain.load (std::memory_order_relaxed);
            for (int k = 0; k < n; ++k)
                lb[k] = ltcEncoder.sample (timecodeFramesAt (tapePosBuf[k]), rate, gain);
        }
        else
        {
            juce::FloatVectorOperations::clear (lb, n);
            ltcEncoder.reset();
        }
        sendToOutputs (lb, rt->ltcOut);
        if (ltcToRoute && isRolling) route.send (route::ltcChannel, lb, n);
    }
    route.endBlock (masterOutSig[0], masterOutSig[1], n);   // tracks, master and LTC back to Hawthorne Route; its clock ticks

    // --- LTC in (chase)
    if (chaseSource.load (std::memory_order_relaxed) == (int) ChaseSource::ltc)
    {
        if (auto* in = inputFor (ltcInput.load (std::memory_order_relaxed)))
        {
            const auto base = ltcDecoderCount;
            const auto rate = (timecode::Rate) tcRate.load (std::memory_order_relaxed);
            ltcDecoder.process (in, n, [&] (const timecode::LtcDecoder::Frame& f)
            {
                const auto r = f.drop ? timecode::Rate::fps2997drop
                                      : (rate == timecode::Rate::fps2997drop ? timecode::Rate::fps2997 : rate);
                const double tcSec = (double) (timecode::toFrames (f.time, r) + 1) / timecode::fps (r);
                observe (tcSec, deviceClock + (f.endSample - base));
            });
            ltcDecoderCount += n;
        }
    }

    // --- Latency ping: one click out, time it coming back
    if (pingState.load (std::memory_order_relaxed) == PingState::running)
    {
        if (pingRequested.exchange (false))
        {
            const int a = juce::isPositiveAndBelow (pingOut.load(), (int) absToActiveOut.size()) ? absToActiveOut[(size_t) pingOut.load()] : -1;
            if (juce::isPositiveAndBelow (a, numOutputs) && outputs[a] != nullptr)
            {
                outputs[a][0] += 0.5f;
                pingSentAt = deviceClock;
            }
            else
                pingState = PingState::failed;
        }
        else if (pingSentAt >= 0)
        {
            if (auto* in = inputFor (pingIn.load()))
            {
                for (int i = 0; i < n; ++i)
                    if (std::abs (in[i]) > 0.05f)
                    {
                        pingResult = (int) (deviceClock + i - pingSentAt);
                        pingState = PingState::done;
                        break;
                    }
            }

            if (pingState.load() == PingState::running && deviceClock - pingSentAt > (juce::int64) deviceSampleRate.load())
                pingState = PingState::failed; // nothing came back within a second
        }
    }

    deviceClock += n;

    // Punch-out crossfade finished: the pass ends exactly here.
    if (rp != nullptr && fadeOutActive)
    {
        fadeOutLeft -= pushCount;
        if (fadeOutLeft <= 0)
        {
            fadeOutActive = false;
            recording = false;
            passEnded = true;
        }
    }

    // Advance the tape - only if nobody located us mid-block.
    if (isRolling)
    {
        const double whole = std::floor (endFrac);
        if (position.compare_exchange_strong (pos, juce::jmax ((juce::int64) 0, pos + (juce::int64) whole)))
            posFrac = pos + (juce::int64) whole < 0 ? 0.0 : endFrac - whole;
        else
            posFrac = 0.0;
        if (fromFeeder)
        {
            if (! reversing && r0 > 0.0 && r1 > 0.0) reverseHold = juce::jmax (1, reverseHold - n);
            if (reverseHold <= 1 && atSpeed && ! reversing && ! pokeMissed)
            {
                reverseHold = 0;
                reverseFeed.setActive (false);
                if (posFrac != 0.0)       // forwards and up to speed: back on whole samples
                {
                    auto p = position.load();
                    if (posFrac >= 0.5) position.compare_exchange_strong (p, p + 1);
                    posFrac = 0.0;
                }
            }
        }
        if (reversing && position.load() <= 0)
        {
            playing = false;            // backwards off the head of the reel: it stops there
            reverseA = false;
            if (recording.load()) { recording = false; passEnded = true; }   // (a backwards take ends there too)
            reverseHold = 0;
            reverseFeed.setActive (false);
        }
        ringNextPos = position.load();

        // Cycle: back to the loop start (the standby readers are already there).
        const auto ls = loopS.load (std::memory_order_relaxed), le = loopE.load (std::memory_order_relaxed);
        if (cycleOn.load (std::memory_order_relaxed) && ls >= 0 && le > ls && ! reversing)
        {
            auto p = position.load();
            if (p >= le)
            {
                if (recording.load())
                {
                    recording = false;
                    fadeOutActive = false;
                    passEnded = true;
                }
                if (windPhysicsA.load (std::memory_order_relaxed) && chaseSource.load (std::memory_order_relaxed) == 0)
                {
                    // like a real autolocator: the transport spools back to the loop start and plays again
                    loopWindReq = true;
                }
                else if (position.compare_exchange_strong (p, ls))
                {
                    posFrac = 0.0;
                    const juce::SpinLock::ScopedTryLockType sl (graphSwapLock);
                    if (sl.isLocked())
                        if (auto* sb = standbyGraph.load())
                        {
                            standbyGraph.store (graph.load());
                            graph.store (sb);
                        }
                    loopJumps.fetch_add (1);
                }
            }
        }
    }
}

//==============================================================================
// Tempo, click, timecode

void TapeEngine::setTempo (double bpm, int beatsPerBar, double barOne) noexcept
{
    const double sr = reel != nullptr ? reel->sampleRate : 48000.0;
    tempoSpb = bpm > 0.0 ? sr * 60.0 / bpm : 0.0;
    tempoBpb = juce::jmax (1, beatsPerBar);
    tempoBarOne = barOne;
}

void TapeEngine::setClick (bool on, double levelDb)
{
    clickOn = on;
    clickGain = (double) juce::Decibels::decibelsToGain (levelDb);
    if (reel != nullptr) { reel->clickOn = on; reel->clickLevelDb = levelDb; saveReel(); }
}

void TapeEngine::setClickToMaster (bool on)
{
    clickToMaster = on;
    if (reel != nullptr) { reel->clickToMaster = on; saveReel(); }
}

void TapeEngine::setClickOutputs (const ChannelList& outs)
{
    if (reel == nullptr) return;
    reel->clickOutputs = outs;
    rebuildRouting();
    saveReel();
}

void TapeEngine::setTimecodeFormat (timecode::Rate r, double startSeconds)
{
    tcRate = (int) r;
    tcStart = juce::jmax (0.0, startSeconds);
    if (reel != nullptr) { reel->tcRate = (int) r; reel->tcStartSeconds = tcStart; saveReel(); }
}

void TapeEngine::setLtcOutputs (const ChannelList& outs, double levelDb)
{
    ltcGain = (double) juce::Decibels::decibelsToGain (levelDb);
    if (reel == nullptr) return;
    reel->ltcOutputs = outs;
    reel->ltcLevelDb = levelDb;
    rebuildRouting();
    saveReel();
}

double TapeEngine::timecodeFramesAt (double tapePos) const noexcept
{
    const double sr = reel != nullptr ? reel->sampleRate : juce::jmax (1000.0, deviceSampleRate.load());
    return (tapePos / sr + tcStart.load (std::memory_order_relaxed)) * timecode::fps ((timecode::Rate) tcRate.load (std::memory_order_relaxed));
}

void TapeEngine::setChase (ChaseSource src, int ltcInputChannel)
{
    // inside MELVILLE, LTC comes in on its own jack (device input 96, after the 96 TRACK INs)
    ltcInput = patchbayInputs ? route::maxTracks : ltcInputChannel;
    chaseSource = (int) src;
    obsDev = -1;
    obsPrevDev = -1;
    pendingStart = -1;
    chaseRolling = false;
}

void TapeEngine::observe (double tcSeconds, juce::int64 devSample) noexcept
{
    obsPrevTc.store (obsTc.load (std::memory_order_relaxed), std::memory_order_relaxed);
    obsPrevDev.store (obsDev.load (std::memory_order_relaxed), std::memory_order_relaxed);
    obsTc.store (tcSeconds, std::memory_order_relaxed);
    obsDev.store (devSample, std::memory_order_release);
}

void TapeEngine::pushTimecode (double tcSeconds, double atMs) noexcept
{
    const double sr = juce::jmax (1000.0, deviceSampleRate.load());
    const auto dev = pubClock.load() + (juce::int64) std::llround ((atMs - pubMs.load()) * sr / 1000.0);
    observe (tcSeconds, dev);
}

double TapeEngine::chaseTarget (juce::int64 devSample) const noexcept
{
    const double sr = juce::jmax (1000.0, deviceSampleRate.load (std::memory_order_relaxed));
    const double tc = obsTc.load (std::memory_order_relaxed) + (double) (devSample - obsDev.load (std::memory_order_relaxed)) / sr;
    return (tc - tcStart.load (std::memory_order_relaxed)) * sr;
}

TapeEngine::ChaseStatus TapeEngine::getChaseStatus() const noexcept
{
    ChaseStatus st;
    const auto dev = obsDev.load();
    if (chaseSource.load() == 0 || dev < 0)
        return st;
    const double sr = juce::jmax (1000.0, deviceSampleRate.load());
    const auto devNow = pubClock.load() + (juce::int64) ((juce::Time::getMillisecondCounterHiRes() - pubMs.load()) * sr / 1000.0);
    st.receiving = devNow - dev < (juce::int64) (0.4 * sr);
    st.running = st.receiving && obsTc.load() > obsPrevTc.load() && dev - obsPrevDev.load() < (juce::int64) (0.5 * sr);
    st.tcSeconds = obsTc.load() + (st.running ? (double) (devNow - dev) / sr : 0.0);
    st.locked = st.running && chaseRolling.load() && chaseLocked.load();
    st.errorMs = chaseErrMs.load();
    return st;
}

TapeEngine::TapeSnapshot TapeEngine::getTapeSnapshot() const noexcept
{
    TapeSnapshot s;
    s.tapePos = pubTapePos.load();
    s.rate = pubRate.load();
    s.atMs = pubMs.load();
    s.rolling = pubRolling.load();
    s.sampleRate = reel != nullptr ? reel->sampleRate : juce::jmax (1000.0, deviceSampleRate.load());
    return s;
}

void TapeEngine::chaseTick()
{
    // Message thread: the transport side of chasing (locate, roll, stop).
    static double lastObsTc = -1.0;
    if (chaseSource.load() == 0 || reel == nullptr)
    {
        chaseRolling = false;
        pendingStart = -1;
        return;
    }

    const auto st = getChaseStatus();
    const double sr = juce::jmax (1000.0, deviceSampleRate.load());
    const auto devNow = pubClock.load() + (juce::int64) ((juce::Time::getMillisecondCounterHiRes() - pubMs.load()) * sr / 1000.0);

    if (st.running)
    {
        if (! playing && pendingStart.load() < 0 && checkCanRoll().isEmpty())
        {
            // park a little ahead of the timecode and roll the moment it gets there
            const auto startDev = devNow + (juce::int64) (0.3 * sr);
            const double target = chaseTarget (startDev);
            if (target >= 0.0)
            {
                locate ((juce::int64) std::llround (target));
                pendingStart = startDev;
                chaseRolling = true;
            }
        }
        else if (playing && ! recording && std::abs (chaseTarget (devNow) - (double) position.load()) > 0.5 * sr)
        {
            playing = false;     // too far out: re-park and roll again
            chaseRolling = false;
        }
        else if (playing)
        {
            chaseRolling = true;
        }
    }
    else
    {
        if (chaseRolling.load() || pendingStart.load() >= 0)
        {
            pendingStart = -1;
            if (playing) stop();
            chaseRolling = false;
        }

        // A parked master (e.g. a locate in Reaper sends a full-frame message): follow it.
        if (st.receiving && ! playing && obsTc.load() != lastObsTc)
        {
            const double target = chaseTarget (obsDev.load());
            if (target >= 0.0) locate ((juce::int64) std::llround (target));
        }
    }
    lastObsTc = obsTc.load();
}

//==============================================================================
// Message thread: transport

juce::String TapeEngine::checkCanRoll() const
{
    if (reel == nullptr)
        return "No reel is on the deck - load one from the Library.";

    if (! deviceRunning)
        return "The audio device is not running.\nOpen Audio Settings and choose a device.";

    if (std::abs (deviceSampleRate.load() - reel->sampleRate) > 0.5)
        return "The audio device is running at " + juce::String (deviceSampleRate.load() / 1000.0, 1)
             + " kHz but this reel is " + juce::String (reel->sampleRate / 1000.0, 1)
             + " kHz.\nChange the sample rate in Audio Settings.";

    return {};
}

juce::String TapeEngine::play()
{
    if (reverseLatch.load())
        return playReverse();       // REVERSE is latched: PLAY plays backwards
    if (playing)
    {
        reverseA = false;           // rolling backwards: turn round, forwards again
        return {};
    }
    reverseA = false;

    if (auto err = checkCanRoll(); err.isNotEmpty())
        return err;

    if (wind.active)
    {
        // Play while spooling: brake, then roll from wherever the tape stops.
        wind.braking = true;
        wind.rollAfter = true;
        return {};
    }

    primeReaders (position.load());
    playing = true;
    return {};
}

juce::String TapeEngine::playReverse()
{
    if (reverseA.load())
        return {};
    if (recording)
        return "Hawthorne is recording - punch out first, then play the tape backwards.";
    if (chaseSource.load() != 0)
        return "Hawthorne is chasing timecode - the tape can't play backwards while it follows another clock.";
    if (auto err = checkCanRoll(); err.isNotEmpty())
        return err;

    windCancel();
    apSession = false;
    reverseFeed.prime (position.load());       // the tape behind us, in memory before we roll
    reverseFeed.setActive (true);
    reverseA = true;
    if (! playing)
    {
        currentRate = -std::abs (targetRate.load());   // from stop: straight off backwards, as PLAY starts straight off
        playing = true;
    }
    return {};
}

juce::String TapeEngine::setReverseMode (bool on)
{
    if (on == reverseLatch.load())
        return {};
    if (on)
    {
        if (recording)
            return "Hawthorne is recording forwards - punch out first, then switch to REVERSE.";
        if (chaseSource.load() != 0)
            return "Hawthorne is chasing timecode - the tape can't run backwards while it follows another clock.";
        if (playing && ! reverseA.load())
            if (auto err = playReverse(); err.isNotEmpty())
                return err;
        reverseLatch = true;
        return {};
    }
    reverseLatch = false;
    if (recording && reverseA.load())
        punchOut();
    if (playing && reverseA.load())
        reverseA = false;           // turn round: forwards again
    return {};
}

juce::String TapeEngine::recordReverse()
{
    if (chaseSource.load() != 0)
        return "Hawthorne is chasing timecode - it can't record backwards while it follows another clock.";
    if (std::abs (targetRate.load() - 1.0) > 1.0e-9)
        return "Recording backwards runs the tape at the reel's own speed.\nTurn varispeed off and set the deck to the reel's speed.";
    if (auto err = checkCanRoll(); err.isNotEmpty())
        return err;

    windCancel();
    apSession = false;
    if (auto err = beginRecordPass (false, true); err.isNotEmpty())
        return err;

    if (! reverseA.load())
    {
        reverseFeed.prime (position.load());
        reverseFeed.setActive (true);
        reverseA = true;
    }
    if (! playing)
        currentRate = -1.0;
    recording = true;
    playing = true;
    return {};
}

juce::String TapeEngine::record()
{
    if (recording)
        return {};
    if (reverseLatch.load())
        return recordReverse();
    if (reverseA.load() || (playing && currentRate.load() < 0.0))
        return "The tape is playing backwards - play it forwards to record.";

    if (auto err = checkCanRoll(); err.isNotEmpty())
        return err;

    windCancel();

    if (auto err = beginRecordPass(); err.isNotEmpty())
        return err;

    if (! playing)
        primeReaders (position.load());

    recording = true;
    playing = true;
    return {};
}

void TapeEngine::punchOut()
{
    if (recording || ownedPass != nullptr)
        endRecordPass();
}

void TapeEngine::stop()
{
    apSession = false;
    punchOut();
    playing = false;
    reverseA = false;
    reverseFeed.setActive (false);

    if (wind.active)
    {
        wind.braking = true;        // STOP while spooling: the brakes come on
        wind.rollAfter = false;
    }
}

void TapeEngine::locate (juce::int64 samplePos)
{
    if (recording)
        return;

    windCancel();
    position.store (juce::jmax ((juce::int64) 0, samplePos));

    if (! playing)
        primeReaders (position.load(), false);    // (start loading there; PLAY waits if it must)
}

//==============================================================================
// Tape wind: a real transport spools to the locate point.
//
// Speeds are in tape inches per second, so a 7.5 ips reel spools through its
// time twice as fast as a 15 ips one, as on a real machine.
namespace windModel
{
    constexpr double maxIps     = 360.0;   // full fast wind
    constexpr double accelTime  = 1.6;     // s from stop to full wind
    constexpr double brakeTime  = 1.1;     // s from full wind to stop
    constexpr double brakeLate  = 0.92;    // brakes a touch late: overshoots, then creeps back
    constexpr double creepIps   = 30.0;    // slow creep onto the locate point
    constexpr double creepAccel = 0.25;    // s to reach creep speed
}

void TapeEngine::spoolWind (int direction)
{
    if (recording || reel == nullptr || getChase() != ChaseSource::off) return;
    const auto pos = position.load();
    const auto sr = juce::jmax (1.0, reel->sampleRate);
    // to the head of the tape, or on to the end of what's on it (and past, if it's already there)
    const auto end = juce::jmax (getReelLength(), pos + (juce::int64) (600.0 * sr));
    if (playing) playing = false;
    reverseA = false;
    windTo (direction < 0 ? 0 : end, false, true);
    wind.rollAfter = false;
}

void TapeEngine::windTo (juce::int64 target, bool rollAfter, bool spoolAlways)
{
    reverseA = false;            // (a wind drops out of reverse play: it rolls forwards after, if it rolls)
    reverseFeed.setActive (false);
    if (recording)
        return;

    target = juce::jmax ((juce::int64) 0, target);

    if ((! windPhysics && ! spoolAlways) || reel == nullptr || getChase() != ChaseSource::off)
    {
        locate (target);
        if (rollAfter && ! playing) play();
        return;
    }

    if (! wind.active)
    {
        wind = {};
        wind.pos = (double) position.load();
        wind.rollAfter = playing.load() || rollAfter;
        if (playing)
            playing = false;          // lifters out, spool, then play again
    }
    if (target == (juce::int64) wind.pos && ! wind.active)
    {
        windFinish (target);
        return;
    }

    if (! wind.active)
    {
        windPosA.store (wind.pos);
        windVelA.store (0.0);
    }
    if (rollAfter) wind.rollAfter = true;     // (also when re-aiming a wind already braking from STOP)
    windActiveA = true;
    wind.active = true;
    wind.braking = false;
    wind.creeping = false;
    wind.target = target;
    wind.lastMs = juce::Time::getMillisecondCounterHiRes();
}

void TapeEngine::windCancel()
{
    windActiveA = false;
    wind.active = false;
    wind.rollAfter = false;
}

void TapeEngine::windFinish (juce::int64 at)
{
    const bool roll = wind.rollAfter;
    wind = {};
    windActiveA = false;
    position.store (juce::jmax ((juce::int64) 0, at));
    primeReaders (position.load(), roll);      // (stopped: just start loading - PLAY waits if it must)
    if (roll)
        play();
}

void TapeEngine::windStep()
{
    if (! wind.active)
        return;
    if (reel == nullptr || recording) { windCancel(); return; }

    // (quick wind: the same top speed, but fast brakes, no overshoot)
    const bool quick = windStyle != 2;
    const double maxIps = windModel::maxIps;
    const double accelTime  = quick ? 0.5  : windModel::accelTime;
    const double brakeTime  = quick ? 0.3  : windModel::brakeTime;
    const double brakeLate  = quick ? 1.0  : windModel::brakeLate;
    const double creepIps   = quick ? 60.0 : windModel::creepIps;
    const double creepAccel = quick ? 0.08 : windModel::creepAccel;
    const double now = juce::Time::getMillisecondCounterHiRes();
    const double dt = juce::jlimit (0.0, 0.1, (now - wind.lastMs) / 1000.0);
    wind.lastMs = now;

    const double sr = reel->sampleRate;
    const double perIps = sr / juce::jmax (1.0, reel->ips);     // samples/s of tape time per 1 ips
    auto sgn = [] (double x) { return x < 0.0 ? -1.0 : 1.0; };
    auto towards = [] (double v, double goal, double step) { return v < goal ? juce::jmin (goal, v + step) : juce::jmax (goal, v - step); };

    // Fast wind is the take-up motor turning its reel: the fuller that reel, the faster the tape goes.
    // Winding forward from the head of the reel starts slower and gets quicker; rewinding, the reverse.
    const double len = juce::jmax (1.0, (double) juce::jmax (getReelLength(), (juce::int64) (wind.pos + 1.0), wind.target));
    const double along = juce::jlimit (0.0, 1.0, wind.pos / len);
    const double dirNow = wind.vel != 0.0 ? sgn (wind.vel) : sgn ((double) wind.target - wind.pos);
    const double takeUp = dirNow > 0.0 ? along : 1.0 - along;               // how full the reel winding on is
    const double pack = 0.72 + 0.56 * std::sqrt (0.25 + 0.75 * takeUp) - 0.28;  // radius of its pack, roughly (0.72..1.0)
    const double vmax = maxIps * perIps * (quick ? 1.0 : pack), accel = maxIps * perIps / accelTime, brake = maxIps * perIps / brakeTime;
    const double creepV = creepIps * perIps, creepA = creepV / creepAccel;

    // (quick wind lands straight on a locate point; STOP always has the real brakes)
    const bool quickBrakes = quick && ! wind.braking;
    // Braking: the reel motors pull against the spin (strongest at speed, easing as it slows); then
    // under the last bit of speed the mechanical band brakes grab and stop the reels hard.
    const double grabV = 0.05 * maxIps * perIps;
    auto brakeAt = [&] (double v)
    {
        const double a = std::abs (v);
        if (quickBrakes) return brake;
        return a < grabV ? brake * 2.6 : brake * (0.5 + 0.75 * a / (maxIps * perIps));
    };
    // how far the tape runs before it stops, from speed v (the same braking, summed up)
    auto stoppingDistance = [&] (double v)
    {
        if (quickBrakes) return v * v / (2.0 * brake);
        const double a = std::abs (v), c = 0.5, k = 0.75 / (maxIps * perIps);
        const double motor = a > grabV ? ((k * a - c * std::log ((c + k * a))) - (k * grabV - c * std::log ((c + k * grabV)))) / (brake * k * k) : 0.0;
        const double g = juce::jmin (a, grabV);
        return motor + g * g / (2.0 * brake * 2.6);
    };

    // brakes on: the tape (stretched a little between the reels) springs back and settles
    if (wind.settling)
    {
        wind.settleT += dt;
        const double t = wind.settleT;
        wind.pos = juce::jmax (0.0, wind.settleFrom - wind.settleAmp * (1.0 - std::exp (-t / 0.035) * std::cos (2.0 * juce::MathConstants<double>::pi * t / 0.11)));
        wind.vel = 0.0;
        position.store ((juce::int64) wind.pos);
        windPosA.store (wind.pos);
        windVelA.store (0.0);
        if (t > 0.22)
        {
            const bool toTarget = ! wind.braking && std::abs ((double) wind.target - wind.pos) < 0.05 * sr;
            wind.settling = false;
            if (wind.braking || toTarget) windFinish (toTarget ? wind.target : (juce::int64) wind.pos);
            else wind.creeping = true;     // (a little off the mark: creep onto it)
        }
        return;
    }
    auto settle = [&] ()
    {
        // the harder it was going, the more it springs back (up to about an inch of tape)
        const double inches = quickBrakes ? 0.0 : juce::jlimit (0.0, 1.0, wind.peakV / (maxIps * perIps)) * 0.9;
        wind.settling = inches > 0.05;
        wind.settleFrom = wind.pos;
        wind.settleAmp = sgn (wind.lastDir) * inches * perIps;
        wind.settleT = 0.0;
        wind.peakV = 0.0;
        return wind.settling;
    };

    if (wind.vel != 0.0) wind.lastDir = wind.vel;
    wind.peakV = juce::jmax (wind.peakV, std::abs (wind.vel));

    double err = (double) wind.target - wind.pos;

    if (wind.braking)
    {
        wind.vel = towards (wind.vel, 0.0, brakeAt (wind.vel) * dt);
        wind.pos += wind.vel * dt;
        if (wind.pos <= 0.0) { wind.pos = 0.0; wind.vel = 0.0; }
        position.store ((juce::int64) wind.pos);
        windPosA.store (wind.pos);
        windVelA.store (wind.vel);
        if (wind.vel == 0.0 && ! settle())
            windFinish ((juce::int64) wind.pos);
        return;
    }

    // Short hops (and the end of a long one) go at creep speed.
    if (! wind.creeping && ! wind.moved && std::abs (err) < 0.6 * creepV)
        wind.creeping = true;

    if (! wind.creeping)
    {
        const double dir = sgn (err);
        const double stopping = stoppingDistance (wind.vel);
        const bool towardTarget = wind.vel * dir >= 0.0;

        if (towardTarget && std::abs (err) > stopping * brakeLate)
            wind.vel = towards (wind.vel, dir * vmax, accel * dt);
        else
            wind.vel = towards (wind.vel, 0.0, brakeAt (wind.vel) * dt);

        wind.pos += wind.vel * dt;
        wind.moved = true;
        if (wind.pos <= 0.0) { wind.pos = 0.0; wind.vel = 0.0; }

        if (wind.vel == 0.0)
        {
            err = (double) wind.target - wind.pos;
            if (settle()) return;      // (brakes on from speed: spring back, settle, then creep if it must)
            if (std::abs (err) < 0.002 * sr) { windFinish (wind.target); return; }
            wind.creeping = true;      // overshot (or fell short): creep onto it
        }
    }
    else
    {
        const double dir = sgn (err);
        const double goal = dir * juce::jmin (creepV, std::sqrt (2.0 * creepA * std::abs (err)));
        wind.vel = towards (wind.vel, goal, creepA * dt);
        const double before = err;
        wind.pos += wind.vel * dt;
        err = (double) wind.target - wind.pos;
        if (std::abs (err) < 0.0005 * sr || sgn (err) != sgn (before) || wind.pos < 0.0)
        {
            windFinish (wind.target);
            return;
        }
    }

    position.store ((juce::int64) wind.pos);
    windPosA.store (wind.pos);
    windVelA.store (wind.vel);
    windActiveA.store (true);
}

//==============================================================================
// Autolocator

void TapeEngine::setPunchPoints (juce::int64 in, juce::int64 out)
{
    if (reel == nullptr) return;
    reel->punchIn = in;
    reel->punchOut = out;
    updateLoopRegion();
    saveReel();
}

void TapeEngine::setAutoPunch (bool on)  { if (reel != nullptr && ! recording) { reel->autoPunch = on; updateLoopRegion(); saveReel(); } }
void TapeEngine::setRehearse (bool on)   { if (reel != nullptr && ! recording) { reel->rehearse = on; rehearseOn = on; saveReel(); } }

void TapeEngine::setCycle (bool on)
{
    if (reel == nullptr) return;
    reel->cycle = on;
    cycleOn = on;
    updateLoopRegion();
    saveReel();
    rebuildPlaybackGraph();      // the standby readers for the loop start
}

void TapeEngine::setRolls (double pre, double post)
{
    if (reel == nullptr) return;
    reel->preRoll = juce::jlimit (0.0, 30.0, pre);
    reel->postRoll = juce::jlimit (0.0, 30.0, post);
    updateLoopRegion();
    saveReel();
}

void TapeEngine::updateLoopRegion()
{
    if (reel == nullptr || reel->punchIn < 0 || reel->punchOut <= reel->punchIn)
    {
        loopS = -1; loopE = -1;
        return;
    }
    const double sr = reel->sampleRate;
    if (reel->autoPunch)
    {
        // a punch over and over: pre-roll, punch, post-roll, round again
        const int lat = getRoundTrip() + getTapeLatency();
        loopS = juce::jmax ((juce::int64) 0, reel->punchIn - (juce::int64) (reel->preRoll * sr));
        loopE = reel->punchOut + lat + fadeLen + (juce::int64) (juce::jmax (0.25, reel->postRoll) * sr);
    }
    else
    {
        loopS = reel->punchIn;
        loopE = reel->punchOut;
    }
}

juce::String TapeEngine::autoRecord()
{
    if (reel == nullptr || recording || apSession) return {};
    if (reverseLatch.load())
        return "Auto punch runs forwards - switch REVERSE off first.";
    if (reel->punchIn < 0 || reel->punchOut <= reel->punchIn)
        return "Set the punch IN and OUT points first.";
    if (auto err = checkCanRoll(); err.isNotEmpty())
        return err;

    updateLoopRegion();
    int lat = getRoundTrip() + getTapeLatency();
    if (! reel->rehearse)
    {
        if (ownedPass != nullptr) endRecordPass();
        if (auto err = beginRecordPass (true); err.isNotEmpty())
            return err;
        lat = ownedPass->latency;
    }

    const double sr = reel->sampleRate;
    apInB  = reel->punchIn + lat;
    apOutB = reel->punchOut + lat;
    apPostStop = reel->punchOut + lat + fadeLen + (juce::int64) (reel->postRoll * sr);
    apSession = true;

    const auto start = reel->cycle && loopS.load() >= 0 ? loopS.load()
                                                         : juce::jmax ((juce::int64) 0, reel->punchIn - (juce::int64) (reel->preRoll * sr));
    if (playing)
    {
        // already rolling: carry on if the punch is still ahead, else go back for the pre-roll
        if (position.load() > apInB.load() - (juce::int64) (0.05 * sr))
            windTo (start, true);
    }
    else
        windTo (start, true);
    return {};
}

void TapeEngine::punchOutSmooth()
{
    if (ownedPass != nullptr && ownedPass->reverse)
    {
        apSession = false;
        punchOut();                 // a backwards pass is crossfaded when it's written to the tape
        return;
    }
    if (recording && playing && pass.load() != nullptr)
    {
        fadeOutReq = true;        // the audio thread crossfades and ends the pass; tick() tidies up
        apSession = false;
        return;
    }
    apSession = false;
    punchOut();
}

void TapeEngine::setMachine (int m)
{
    machineA = tape::validMultitrack (m);
    if (reel != nullptr) { reel->machine = machineA.load(); saveReel(); }
}

void TapeEngine::setNoiseReduction (int system)
{
    nrSystemA = juce::jlimit (0, nr::numSystems - 1, system);
    if (reel != nullptr)
    {
        reel->noiseReduction = nrSystemA.load();
        reel->info.set ("Noise Reduction", nrSystemA.load() == nr::none ? juce::String ("None") : juce::String (nr::info (nrSystemA.load()).name));
        saveReel();
    }
}

void TapeEngine::setMasterNr (int system)
{
    if (reel == nullptr || ! juce::isPositiveAndBelow (reel->activeMaster, (int) reel->masters.size())) return;
    reel->masters[(size_t) reel->activeMaster].nr = juce::jlimit (0, nr::numSystems - 1, system);
    masterNrA = reel->masters[(size_t) reel->activeMaster].nr;
    saveReel();
}

void TapeEngine::setAlignment (int levelDb, double biasDb)
{
    alignLevelA = juce::jlimit (0, 9, levelDb);
    alignBiasA = juce::jlimit (-1.0, 4.0, biasDb);
    ++alignVersion;
    if (reel != nullptr)
    {
        reel->alignLevel = alignLevelA.load();
        reel->alignBias = alignBiasA.load();
        reel->info.set ("Alignment", (alignLevelA.load() == 0 ? juce::String ("0") : "+" + juce::String (alignLevelA.load()))
                                     + " / " + juce::String (tape::levelFluxivity (alignLevelA.load())) + " nWb/m, bias "
                                     + (alignBiasA.load() >= 0 ? "+" : "") + juce::String (alignBiasA.load(), 1) + " dB @ 10k");
        saveReel();
    }
}

void TapeEngine::setTrackNr (int track, int mode)
{
    if (! juce::isPositiveAndBelow (track, kMaxTracks)) return;
    nrModeA[(size_t) track] = juce::jlimit (0, nr::numModes - 1, mode);
    if (reel != nullptr && track < reel->numTracks) { reel->tracks[(size_t) track].nrMode = nrModeA[(size_t) track].load(); saveReel(); }
}

void TapeEngine::setMasterMachine (int m)
{
    masterMachineA = tape::validMaster (m);
    if (reel != nullptr) { reel->masterMachine = masterMachineA.load(); saveReel(); }
}

void TapeEngine::setCustomMachine (bool twoTrack, const tape::MachineParts& parts, const juce::String& name, bool save)
{
    tape::customSlot (twoTrack).set (parts, name.toStdString());
    if (reel != nullptr)
    {
        (twoTrack ? reel->customMaster : reel->customMachine) = tape::tidy (parts);
        (twoTrack ? reel->customMasterName : reel->customMachineName) = name;
    }
    if (! save)
    {
        if (twoTrack) { masterMachineA = tape::customMachine; if (reel != nullptr) reel->masterMachine = tape::customMachine; }
        else          { machineA = tape::customMachine;       if (reel != nullptr) reel->machine = tape::customMachine; }
        return;
    }
    if (twoTrack) setMasterMachine (tape::customMachine);
    else          setMachine (tape::customMachine);
}

void TapeEngine::setLifterDefeat (bool on)
{
    lifterDefeat = on;
    if (on) requestSpool();
}

void TapeEngine::requestSpool()
{
    if (reel == nullptr || recording) return;
    juce::Array<juce::File> files;
    for (int t = 0; t < reel->numTracks; ++t)
        files.add (reel->getTapeFile (t));        // one per track, in order (missing = silent)
    for (int side = 0; side < 2; ++side)
        files.add (reel->getMasterFile (reel->activeMaster, side));     // then the 2-track's: it chatters too
    spool.request (files);
}

juce::String TapeEngine::setSpeed (double deckIps, bool variOn, double variPercent, bool save)
{
    if (recording)
        return "The speed can't change while recording.";

    if (reel == nullptr)
        return {};

    reel->deckIps = (deckIps == 7.5 || deckIps == 30.0) ? deckIps : 15.0;
    reel->variOn = variOn;
    reel->variPercent = juce::jlimit (minVarispeedPercent, maxVarispeedPercent, variPercent);
    targetRate = reel->getSpeedRatio();

    if (save)
        saveReel();
    return {};
}

//==============================================================================
// Message thread: tracks

void TapeEngine::setArmed (int t, bool shouldArm)
{
    if (! juce::isPositiveAndBelow (t, numTracks.load()) || recording)
        return;

    armed[(size_t) t] = shouldArm;

    if (reel != nullptr)
    {
        reel->tracks[(size_t) t].armed = shouldArm;
        saveReel();
    }
}

int TapeEngine::trackInputChannel (int t) const noexcept
{
    if (patchbayInputs) return t;     // MELVILLE: the track's own TRACK IN jack
    return reel != nullptr ? reel->tracks[(size_t) t].input : t;
}

void TapeEngine::setInput (int t, int ch)
{
    if (reel == nullptr || ! juce::isPositiveAndBelow (t, numTracks.load()) || (recording && armed[(size_t) t]))
        return;

    reel->tracks[(size_t) t].input = ch;
    rebuildRouting();
    saveReel();
}

void TapeEngine::setTrackToMix (int t, bool on)
{
    if (reel == nullptr || ! juce::isPositiveAndBelow (t, kMaxTracks)) return;
    reel->tracks[(size_t) t].toMix = on;
    rebuildRouting();
    saveReel();
}

void TapeEngine::setTrackOutputs (int t, const ChannelList& outs)
{
    if (reel == nullptr || ! juce::isPositiveAndBelow (t, kMaxTracks)) return;
    reel->tracks[(size_t) t].outputs = outs;
    rebuildRouting();
    saveReel();
}

void TapeEngine::setMasterInputs (int side, const ChannelList& ins)
{
    if (reel == nullptr) return;
    reel->master.inputs[(size_t) (side & 1)] = ins;
    rebuildRouting();
    saveReel();
}

void TapeEngine::setMasterOutputs (int side, const ChannelList& outs)
{
    if (reel == nullptr) return;
    reel->master.outputs[(size_t) (side & 1)] = outs;
    rebuildRouting();
    saveReel();
}


//==============================================================================
// Message thread: masters

void TapeEngine::setActiveMaster (int index)
{
    if (reel == nullptr || recording) return;
    reel->activeMaster = juce::isPositiveAndBelow (index, (int) reel->masters.size()) ? index : -1;
    if (reel->activeMaster < 0) setMasterArmed (false);
    saveReel();
    rebuildPlaybackGraph();
    if (lifterDefeat.load()) requestSpool();        // (the chatter is off this master now)
}

void TapeEngine::setMasterArmed (bool on)
{
    if (reel == nullptr || recording) return;
    on = on && reel->activeMaster >= 0;
    masterArmedFlag = on;
    reel->masterArmed = on;
    saveReel();
}

void TapeEngine::setMonitorMaster (bool on)
{
    monitorMasterFlag = on;
    if (reel != nullptr) { reel->monitorMaster = on; saveReel(); }
}

void TapeEngine::mastersChanged()
{
    if (reel != nullptr && ! juce::isPositiveAndBelow (reel->activeMaster, (int) reel->masters.size()))
        reel->activeMaster = reel->masters.empty() ? -1 : 0;
    if (reel == nullptr || reel->activeMaster < 0)
        masterArmedFlag = false;
    rebuildPlaybackGraph();
}

//==============================================================================
// Latency

int TapeEngine::getRoundTrip() const noexcept
{
    const int m = measuredRoundTrip.load();
    return m > 0 ? m : latencySamples.load();
}


int TapeEngine::getMasterBusLatency() const noexcept
{
    auto* rt = ownedRouting.get();
    if (rt == nullptr) return 0;
    return rt->hasReturns ? getRoundTrip() : 0;
}

bool TapeEngine::startPing (int outputChannel, int inputChannel)
{
    if (! deviceRunning || recording || pingState.load() == PingState::running)
        return false;

    pingOut = outputChannel;
    pingIn = inputChannel;
    pingResult = 0;
    pingSentAt = -1;           // audio thread only touches it while running
    pingRequested = true;
    pingState = PingState::running;
    return true;
}

void TapeEngine::rebuildRouting()
{
    auto r = std::make_unique<RoutingTable>();

    for (int t = 0; t < kMaxTracks; ++t)
    {
        if (reel != nullptr)
        {
            const auto& tr = reel->tracks[(size_t) t];
            r->input[(size_t) t] = trackInputChannel (t);
            r->toMix[(size_t) t] = tr.toMix && ! patchbayInputs;     // (in MELVILLE the mix is the desk's, back on MASTER IN)
            r->outputs[(size_t) t].assign (tr.outputs.begin(), tr.outputs.end());
        }
        else
        {
            r->input[(size_t) t] = t;
            r->toMix[(size_t) t] = true;
        }
    }

    for (int side = 0; side < 2; ++side)
    {
        if (reel != nullptr)
        {
            const auto& m = reel->master;
            if (patchbayInputs)
                r->masterIn[(size_t) side] = { route::inputBase + (side == 0 ? route::toMasterLeft : route::toMasterRight) };
            else
                r->masterIn[(size_t) side].assign (m.inputs[(size_t) side].begin(), m.inputs[(size_t) side].end());
            r->masterOut[(size_t) side].assign (m.outputs[(size_t) side].begin(), m.outputs[(size_t) side].end());
            r->hasReturns = r->hasReturns || patchbayInputs || ! m.inputs[(size_t) side].isEmpty();
        }
        else
        {
            r->masterOut[(size_t) side] = { side };
        }
    }


    if (reel != nullptr)
    {
        r->clickOut.assign (reel->clickOutputs.begin(), reel->clickOutputs.end());
        r->ltcOut.assign (reel->ltcOutputs.begin(), reel->ltcOutputs.end());
    }

    if (patchbayInputs)
    {
        // Inside MELVILLE: the tracks, the master and LTC leave by their patchbay jacks (TRACK OUT,
        // MASTER OUT, LTC OUT); Hawthorne's only device output is its CLICK (output 0)
        for (auto& o : r->outputs) o.clear();
        for (auto& o : r->masterOut) o.clear();
        r->ltcOut.clear();
        r->clickOut = { 0 };
    }

    auto old = std::move (ownedRouting);
    ownedRouting = std::move (r);
    routing.store (ownedRouting.get());
    retire (std::move (old));
}

int TapeEngine::getNumArmedTracks() const noexcept
{
    int n = 0;
    for (int t = 0; t < numTracks.load(); ++t)
        n += armed[(size_t) t].load() ? 1 : 0;
    return n;
}

double TapeEngine::getRecordTimeRemainingSeconds() const
{
    if (reel == nullptr)
        return 0.0;

    const auto freeBytes = (double) reel->getFolder().getBytesFreeOnVolume();
    const int files = getNumArmedTracks() + (masterArmedFlag ? 2 : 0);
    const auto bytesPerSec = (double) juce::jmax (1, files) * reel->sampleRate * (reel->bitDepth / 8) * targetRate.load();
    return juce::jmax (0.0, freeBytes - (double) stopRecordingBelowBytes) / bytesPerSec;
}

//==============================================================================
// Message thread: record passes

juce::String TapeEngine::beginRecordPass (bool pendingStart, bool reverse)
{
    jassert (ownedPass == nullptr);

    int numArmed = 0;

    for (int t = 0; t < numTracks.load(); ++t)
    {
        if (! armed[(size_t) t])
            continue;

        ++numArmed;
        const int ch = trackInputChannel (t);

        if (route::isRouteInput (ch))
        {
            if (! route.isConnected())
                return reel->tracks[(size_t) t].name + " is armed on a Hawthorne Route input, but no program is playing into Hawthorne Route.\n"
                       "Choose \"Hawthorne Route\" as the ASIO device in the other program and start it.";
            continue;
        }

        if (NetReceiver::isNetworkInput (ch))
        {
            auto* net = netRx.load();
            if (net == nullptr || ! net->isLive (NetReceiver::slotOf (ch)))
                return reel->tracks[(size_t) t].name + " is armed on a network input that isn't receiving audio.\n"
                       "Check the sender in the NETWORK window.";
            continue;
        }

        if (! juce::isPositiveAndBelow (ch, (int) absToActive.size()) || absToActive[(size_t) ch] < 0)
            return reel->tracks[(size_t) t].name + " is armed but has no active input.\n"
                   "Choose an input for it, or enable more inputs in Audio Settings.";
    }

    const bool recMaster = masterArmedFlag && juce::isPositiveAndBelow (reel->activeMaster, (int) reel->masters.size());

    if (numArmed == 0 && ! recMaster)
        return "Nothing is armed.";

    if (reel->getFolder().getBytesFreeOnVolume() < minFreeBytesToRecord)
        return "Not enough free disk space to record safely.\nAt least 500 MB is required.";

    const auto sr = reel->sampleRate;
    // 20 s of buffer per track, less when very many tracks are armed (keeps RAM sane at 96 tracks).
    const double secs = juce::jlimit (5.0, fifoSeconds, fifoBudgetBytes / ((double) (numArmed + (recMaster ? 2 : 0)) * sr * sizeof (float)));
    const int fifoSize = fifoSizeOverride > 0 ? fifoSizeOverride : (int) (sr * secs);
    const int flushInterval = (int) (sr * flushIntervalSeconds);

    auto p = std::make_unique<RecordPass>();
    p->latency = getRoundTrip() + getTapeLatency();     // the tape's record side adds a fixed delay
    p->masterLatency = getMasterBusLatency()
                     + (juce::isPositiveAndBelow (reel->activeMaster, (int) reel->masters.size())
                          && reel->masters[(size_t) reel->activeMaster].stock != 0
                          && reel->masterMachine != tape::noMasterMachine ? tape::recordLatency : 0);
    p->reverse = reverse;
    p->rate = reverse ? -targetRate.load() : targetRate.load();
    p->crossfade = ! reverse && (pendingStart || playing.load());
    p->rsChannel.fill (-1);
    {
        int ch = 0;
        for (int t = 0; t < numTracks.load(); ++t)
            if (armed[(size_t) t]) p->rsChannel[(size_t) t] = ch++;
        // Both resamplers are ready even if the pass turns out to go straight to tape
        // (decided on the first audio block, where the exact tape position is known).
        p->trackRs.prepare (juce::jmax (1, ch), std::abs (p->rate), vsChunk);    // (a backwards pass never resamples)
        p->masterRs.prepare (2, std::abs (p->rate), vsChunk);
    }

    auto abandon = [&p]
    {
        for (auto& s : p->streams)       if (s != nullptr) s->finish();
        for (auto& s : p->masterStreams) if (s != nullptr) s->finish();
    };

    auto openStream = [&] (const juce::File& file, const std::atomic<juce::int64>* startAt, juce::String& err, int late = 0) -> std::shared_ptr<RecordingStream>
    {
        if (! file.existsAsFile() && ! TapeFile::createEmpty (file, sr, err))
            return nullptr;

        auto tape = std::make_unique<TapeFile>();
        if (! reverse)
        {
            if (! tape->open (file, sr, err))
                return nullptr;
            return std::make_shared<RecordingStream> (std::move (tape), file, fifoSize, flushInterval, startAt, late);
        }
        // backwards: the pass goes to a scratch file first, and onto the tape reversed at the end
        const auto scratch = juce::File::getSpecialLocation (juce::File::tempDirectory).getNonexistentChildFile ("hawthorne-reverse", ".wav");
        if (! TapeFile::createEmpty (scratch, sr, err) || ! tape->open (scratch, sr, err))
            return nullptr;
        auto s = std::make_shared<RecordingStream> (std::move (tape), file, fifoSize, flushInterval, startAt, late);
        s->setReverse (scratch, sr);
        return s;
    };

    for (int t = 0; t < numTracks.load(); ++t)
    {
        if (! armed[(size_t) t])
            continue;

        juce::String err;
        // inside MELVILLE: an input from something that runs after Hawthorne (FULLER, when the tape
        // triggers it) arrives a block late - it goes onto the tape that much earlier
        int late = 0;
        if (const auto* rt = routing.load(); rt != nullptr && inputLateness != nullptr)
            if (const int in = rt->input[(size_t) t]; in >= 0)
                late = juce::jmax (0, inputLateness (in));
        p->streams[(size_t) t] = openStream (reel->getTapeFile (t), &p->trackStart, err, late);
        if (p->streams[(size_t) t] == nullptr) { abandon(); return err; }
    }

    if (recMaster)
    {
        p->masterName = reel->masters[(size_t) reel->activeMaster].name;
        for (int side = 0; side < 2; ++side)
        {
            juce::String err;
            p->masterStreams[(size_t) side] = openStream (reel->getMasterFile (reel->activeMaster, side), &p->masterStart, err);
            if (p->masterStreams[(size_t) side] == nullptr) { abandon(); return err; }
        }
    }

    for (auto& s : p->streams)
        if (s != nullptr)
            diskThread.add (s);
    for (auto& s : p->masterStreams)
        if (s != nullptr)
            diskThread.add (s);

    droppedBeforePass = droppedTotal.load();
    diskBufferPeak = 0.0f;

    ownedPass = std::move (p);
    if (pendingStart)
        pendingPass.store (ownedPass.get());     // the audio thread starts it at the punch-in point
    else
        pass.store (ownedPass.get());
    return {};
}

void TapeEngine::endRecordPass()
{
    recording = false;

    if (ownedPass == nullptr)
        return;

    pendingPass.store (nullptr);
    pass.store (nullptr);
    fadeOutReq = false;
    const bool released = waitForAudioThread();
    passEnded = false;

    std::unique_ptr<RecordPass> p = std::move (ownedPass);
    juce::StringArray problems;
    juce::int64 droppedThisPass = 0, passLength = 0;
    juce::Array<int> recorded;

    for (int t = 0; t < kMaxTracks; ++t)
    {
        auto& s = p->streams[(size_t) t];
        if (s == nullptr)
            continue;

        diskThread.remove (s.get());

        if (! s->finish())
            problems.add (reel->tracks[(size_t) t].name + ": writing to tape failed");

        droppedThisPass += s->getDroppedSamples();
        passLength = juce::jmax (passLength, s->getTimelineLength());
        ++tapeGeneration[reel->getTapeFile (t).getFullPathName()]; // tape changed: readers must reload
        recorded.add (t);
    }

    juce::int64 masterLength = 0;
    for (int side = 0; side < 2; ++side)
    {
        auto& s = p->masterStreams[(size_t) side];
        if (s == nullptr)
            continue;

        diskThread.remove (s.get());
        if (! s->finish())
            problems.add (p->masterName + ": writing to tape failed");

        droppedThisPass += s->getDroppedSamples();
        masterLength = juce::jmax (masterLength, s->getTimelineLength());
        ++tapeGeneration[s->getFile().getFullPathName()];
    }

    droppedTotal = droppedBeforePass.load() + droppedThisPass;

    // Every recorded track is kept the length of the reel (silence where unrecorded).
    juce::String padError;
    for (auto& f : reel->equaliseTapeLengths (padError))
        ++tapeGeneration[f.getFullPathName()];
    if (padError.isNotEmpty())
        problems.add (padError);

    // Recording sheet: one line per take
    const bool tracksRecorded = ! recorded.isEmpty();
    if (! tracksRecorded) passLength = masterLength;

    if (const auto first = (tracksRecorded ? p->trackStart : p->masterStart).load();
        p->mode.load() != 0 && passLength > 0)
    {
        TakeEntry e;
        e.take   = reel->nextTake++;
        e.when   = (juce::Time::getCurrentTime() - juce::RelativeTime::seconds ((double) passLength / reel->sampleRate))
                       .formatted ("%d %b %Y  %H:%M");
        e.start  = juce::jmax ((juce::int64) 0, p->reverse ? first - passLength + 1 : first);
        e.end    = p->reverse ? first + 1 : first + passLength;

        // "1-4, 7" style track list
        juce::StringArray parts;
        for (int i = 0; i < recorded.size();)
        {
            int j = i;
            while (j + 1 < recorded.size() && recorded[j + 1] == recorded[j] + 1) ++j;
            parts.add (i == j ? juce::String (recorded[i] + 1)
                              : juce::String (recorded[i] + 1) + "-" + juce::String (recorded[j] + 1));
            i = j + 1;
        }
        e.tracks = parts.joinIntoString (", ");
        if (p->masterName.isNotEmpty())
            e.tracks = e.tracks.isEmpty() ? p->masterName : e.tracks + " + " + p->masterName;
        reel->takeLog.push_back (e);

        if (onTakeLogged)
            onTakeLogged (e);
    }

    if (! released)
        graveyard.push_back (std::shared_ptr<void> (p.release(), [] (void* x) { delete static_cast<RecordPass*> (x); }));

    saveReel();
    rebuildPlaybackGraph();

    if (droppedThisPass > 0 && reel != nullptr)
        alert ("Disk could not keep up",
               juce::String ((double) droppedThisPass / reel->sampleRate * 1000.0, 0)
               + " ms of audio was recorded as silence.\n"
                 "Timing is preserved, but use a faster drive or close other programs.");

    if (! problems.isEmpty())
        alert ("Recording problem", problems.joinIntoString ("\n"));
}

//==============================================================================
// Message thread: playback graph

std::shared_ptr<juce::BufferingAudioReader> TapeEngine::getReader (const juce::File& f, const juce::String& key, bool& isNew)
{
    isNew = false;

    if (auto it = readerCache.find (key); it != readerCache.end())
        return it->second;

    if (! f.existsAsFile())
        return nullptr;

    auto* source = formatManager.createReaderFor (f);
    if (source == nullptr)
        return nullptr;

    const auto sr = reel != nullptr ? reel->sampleRate : 48000.0;
    auto reader = std::make_shared<juce::BufferingAudioReader> (source, prefetchThread, (int) juce::jmax (65536.0, sr * 2.0));
    reader->setReadTimeout (0); // never block the audio thread
    readerCache[key] = reader;
    isNew = true;
    return reader;
}

std::unique_ptr<TapeEngine::PlaybackGraph> TapeEngine::makeGraph (const juce::String& keySuffix, juce::int64 primeAt)
{
    // One reader per tape track. A track's reader is only replaced when its
    // tape has been recorded on (generation bump); others keep playing untouched.
    auto g = std::make_unique<PlaybackGraph>();
    std::vector<Segment> fresh;

    auto addFile = [&] (const juce::File& file, std::vector<Segment>& dest)
    {
        const auto key = file.getFullPathName() + "|" + juce::String (tapeGeneration[file.getFullPathName()]) + keySuffix;
        bool isNew = false;
        auto reader = getReader (file, key, isNew);

        if (reader == nullptr || reader->lengthInSamples <= 0)
            return;

        const Segment seg { reader.get(), 0, reader->lengthInSamples, 0 };
        dest.push_back (seg);
        g->keepAlive.push_back (reader);

        if (isNew)
            fresh.push_back (seg);
    };

    if (reel != nullptr)
    {
        for (int t = 0; t < reel->numTracks; ++t)
        {
            const auto file = reel->getTapeFile (t);
            if (! file.existsAsFile())
                continue;

            addFile (file, g->tracks[(size_t) t]);
        }

        if (juce::isPositiveAndBelow (reel->activeMaster, (int) reel->masters.size()))
            for (int side = 0; side < 2; ++side)
            {
                const auto file = reel->getMasterFile (reel->activeMaster, side);
                if (file.existsAsFile())
                    addFile (file, g->master[(size_t) side]);
            }
    }

    // Prime new readers before the audio thread can see them.
    const auto window = (juce::int64) ((reel != nullptr ? reel->sampleRate : 48000.0) * 0.5);
    for (auto& seg : fresh)
        primeSegment (seg, primeAt, seg.end > primeAt && seg.start < primeAt + window);
    return g;
}

void TapeEngine::rebuildPlaybackGraph()
{
    // Keep playing on the reader set in use (after a loop jump that's the "B" set).
    const bool activeIsB = ownedGraphB != nullptr && graph.load() == ownedGraphB.get();
    const juce::String activeKey = activeIsB ? "|B" : "", standbyKey = activeIsB ? "" : "|B";
    auto g = makeGraph (activeKey, position.load());
    // Cycle: a second set of readers, waiting at the loop start.
    std::unique_ptr<PlaybackGraph> gb;
    if (cycleOn.load() && loopS.load() >= 0)
        gb = makeGraph (standbyKey, loopS.load());

    std::unique_ptr<PlaybackGraph> old, oldB;
    {
        const juce::SpinLock::ScopedLockType sl (graphSwapLock);
        old = std::move (ownedGraph);
        oldB = std::move (ownedGraphB);
        ownedGraph = std::move (g);
        ownedGraphB = std::move (gb);
        graph.store (ownedGraph.get());
        standbyGraph.store (ownedGraphB.get());
    }
    retire (std::move (old));
    retire (std::move (oldB));

    for (auto it = readerCache.begin(); it != readerCache.end();)
        it = it->second.use_count() == 1 ? readerCache.erase (it) : std::next (it);

    if (lifterDefeat.load())
        requestSpool();
    feedReverseFiles();

    masterStockA = reel != nullptr && juce::isPositiveAndBelow (reel->activeMaster, (int) reel->masters.size())
                     ? reel->masters[(size_t) reel->activeMaster].stock : 0;
    masterNrA = reel != nullptr && juce::isPositiveAndBelow (reel->activeMaster, (int) reel->masters.size())
                     ? reel->masters[(size_t) reel->activeMaster].nr : 0;
}

void TapeEngine::feedReverseFiles()
{
    // the same tape for reverse play: each track's file, then the active master's two
    std::vector<juce::File> files ((size_t) kMaxTracks + 2);
    if (reel != nullptr)
    {
        for (int t = 0; t < reel->numTracks && t < kMaxTracks; ++t)
            files[(size_t) t] = reel->getTapeFile (t);
        if (juce::isPositiveAndBelow (reel->activeMaster, (int) reel->masters.size()))
            for (int side = 0; side < 2; ++side)
                files[(size_t) kMaxTracks + (size_t) side] = reel->getMasterFile (reel->activeMaster, side);
    }
    reverseFeed.setFiles (files, reel != nullptr ? reel->sampleRate : 48000.0);
    if (reverseA.load()) reverseFeed.prime (position.load());
}

juce::int64 TapeEngine::getReelLength() const
{
    juce::int64 reel = 0;
    for (int t = 0; t < kMaxTracks; ++t)
        reel = juce::jmax (reel, getTapeLength (t));
    if (ownedGraph != nullptr)
        for (auto& m : ownedGraph->master)
            if (! m.empty()) reel = juce::jmax (reel, m.back().end);
    return reel;
}

juce::int64 TapeEngine::getTapeLength (int track) const
{
    if (ownedGraph == nullptr || ! juce::isPositiveAndBelow (track, kMaxTracks))
        return 0;

    const auto& segs = ownedGraph->tracks[(size_t) track];
    return segs.empty() ? 0 : segs.back().end;
}

void TapeEngine::primeSegment (const Segment& seg, juce::int64 pos, bool waitUntilLoaded)
{
    // Point the reader's read-ahead at where playback will first need it.
    const auto tl = juce::jlimit (seg.start, seg.end - 1, pos);
    const auto filePos = seg.fileStart + (tl - seg.start);
    const int n = (int) juce::jmin ((juce::int64) 4096, seg.end - tl);

    std::array<float, 4096> scratch;
    float* dest = scratch.data();
    const auto deadline = juce::Time::getMillisecondCounter() + 2000;

    while (! seg.reader->read (&dest, 1, filePos, n)
           && waitUntilLoaded
           && juce::Time::getMillisecondCounter() < deadline)
        juce::Thread::sleep (1);
}

void TapeEngine::primeReaders (juce::int64 pos, bool wait)
{
    // Only called while stopped, so the audio thread is not reading.
    auto* active = graph.load();
    if (active == nullptr || reel == nullptr)
        return;

    const auto window = (juce::int64) (reel->sampleRate * 0.5);

    // First point every reader at the new place (so they all load at once, not one after
    // another), then - if asked - wait for the ones needed straight away.
    for (int pass = 0; pass < (wait ? 2 : 1); ++pass)
    {
        for (auto& segs : active->tracks)
            for (auto& seg : segs)
                primeSegment (seg, pos, pass == 1 && seg.end > pos && seg.start < pos + window);
        for (auto& segs : active->master)
            for (auto& seg : segs)
                primeSegment (seg, pos, pass == 1 && seg.end > pos && seg.start < pos + window);
    }
}

//==============================================================================
// Message thread: lifetime + housekeeping

bool TapeEngine::waitForAudioThread()
{
    if (! deviceRunning)
        return true;

    const auto target = callbackCount.load() + 2;
    const auto t0 = juce::Time::getMillisecondCounter();

    while (callbackCount.load() < target)
    {
        if (! deviceRunning)
            return true;

        if (juce::Time::getMillisecondCounter() - t0 > 1000)
            return false;

        juce::Thread::sleep (1);
    }

    return true;
}

template <typename T>
void TapeEngine::retire (std::unique_ptr<T> p)
{
    if (p == nullptr)
        return;

    if (waitForAudioThread())
        p.reset();
    else
        graveyard.push_back (std::shared_ptr<void> (p.release(), [] (void* x) { delete static_cast<T*> (x); }));
}

void TapeEngine::alert (const juce::String& title, const juce::String& msg)
{
    if (onAlert)
        onAlert (title, msg);
}

bool TapeEngine::saveReel()
{
    if (reel == nullptr)
        return false;

    juce::String err;
    if (reel->save (err))
        return true;

    alert ("Could not save the reel", err);
    return false;
}

void TapeEngine::tick()
{
    chaseTick();
    windStep();

    // Hawthorne Route: the reel's name and its tracks' names, arming and mix feeds, for the
    // program on the other end (a few times a second; it only writes when something changed)
    if (++routeInfoTicks >= 8)
    {
        routeInfoTicks = 0;
        juce::StringArray names;
        std::vector<bool> arm, mix;
        const int nt = reel != nullptr ? juce::jmin (reel->numTracks, route::maxTracks) : 0;
        for (int t = 0; t < nt; ++t)
        {
            names.add (reel->tracks[(size_t) t].name);
            arm.push_back (isArmed (t));
            mix.push_back (reel->tracks[(size_t) t].toMix);
        }
        route.publishInfo (reel != nullptr ? reel->getName() : juce::String(), nt, names, arm, mix);
    }

    // Autolocator housekeeping
    if (passEnded.exchange (false) && ownedPass != nullptr)
    {
        endRecordPass();
        // cycling a punch: the next pass waits for the next time round
        if (apSession && cycleOn && reel != nullptr && ! reel->rehearse && (playing || wind.active))
            if (beginRecordPass (true).isNotEmpty())
                apSession = false;
    }
    if (apSession && playing && ! cycleOn && apPostStop >= 0 && position.load() >= apPostStop)
        stop();
    if (loopWindReq.exchange (false) && playing && ! wind.active && cycleOn && loopS.load() >= 0)
        windTo (loopS.load(), true);       // spools back (with CUE you hear it), then rolls again
    if (loopJumps.load() != loopJumpsSeen)
    {
        loopJumpsSeen = loopJumps.load();
        // the readers just left behind now wait at the loop start for next time
        if (auto* sb = standbyGraph.load())
        {
            const auto ls = loopS.load();
            for (auto& segs : sb->tracks) for (auto& seg : segs) primeSegment (seg, ls, false);
            for (auto& segs : sb->master) for (auto& seg : segs) primeSegment (seg, ls, false);
        }
    }

    if (deviceLost.exchange (false))
    {
        const bool wasRecording = recording.load() || ownedPass != nullptr;
        stop();

        juce::String detail;
        {
            const juce::ScopedLock sl (deviceErrorLock);
            detail = pendingDeviceError;
            pendingDeviceError.clear();
        }

        alert ("Audio device stopped",
               (wasRecording ? "Recording stopped. Everything recorded up to that point has been saved.\n" : "")
               + (detail.isNotEmpty() ? "\n" + detail : juce::String()));
    }

    auto* p = ownedPass.get();
    if (p == nullptr)
        return;

    juce::int64 dropped = 0;
    float bufferPeak = 0.0f;
    bool writeFailed = false;

    auto check = [&] (const std::shared_ptr<RecordingStream>& s)
    {
        if (s != nullptr)
        {
            dropped    += s->getDroppedSamples();
            bufferPeak  = juce::jmax (bufferPeak, s->getPeakFifoUsage());
            writeFailed = writeFailed || s->hasError();
        }
    };
    for (auto& s : p->streams)       check (s);
    for (auto& s : p->masterStreams) check (s);

    droppedTotal = droppedBeforePass.load() + dropped;
    diskBufferPeak = bufferPeak;

    if (writeFailed)
    {
        punchOut();
        alert ("Disk write error",
               "Hawthorne could not write to disk, so recording was stopped.\n"
               "Everything recorded up to that point has been kept.");
        return;
    }

    static int freeCheckCounter = 0;
    if (++freeCheckCounter % 10 == 0
        && reel->getFolder().getBytesFreeOnVolume() < stopRecordingBelowBytes)
    {
        punchOut();
        alert ("Disk almost full", "Recording was stopped because the disk is nearly full.\n"
                                   "The take has been saved.");
    }
}

} // namespace hawthorne
