#pragma once

#include <juce_gui_basics/juce_gui_basics.h>
#include "../Engine/TapeStock.h"

namespace hawthorne
{

//==============================================================================
/**
    The look of the machine on the deck: the transport panel, its keys and
    counter, and the meter bridge, styled after the machine model chosen for
    the reel (MACHINE). The master meters follow the 2-track machine.
*/
struct MachineSkin
{
    enum class Keys    { square, cream, bakelite, illuminated, chrome, coloured, ivory };
    enum class Counter { redLed, greenVfd, amberLed, drum };
    enum class Meter   { vu, ledBar, ppm };

    const char* brand;          // badge on the deck
    const char* model;
    // deck
    juce::Colour deck, deckLow, deckEdge, deckText, deckTextDim;
    bool brushed;               // brushed-metal texture
    // keys
    Keys keys;
    juce::Colour key, keyText;
    // counter
    Counter counter;
    juce::Colour counterInk, counterBg;
    // meters
    Meter meter;
    juce::Colour faceTop, faceBottom, meterInk, meterRed, bezel, plate, plateText, needle;
    // meter bridge
    juce::Colour bridge, bridgeRow, bridgeEdge;
    // badge
    juce::Colour badge, badgeText;

    //--------------------------------------------------------------------------
    /** A machine built by the user wears the look of the machine it was given (MachineParts::look),
        with its own name on the badge. */
    static const MachineSkin& custom (bool twoTrack)
    {
        static MachineSkin skins[2] = { multitrack (0), master (0) };
        static std::string names[2];
        static int seen[2] = { -1, -1 };
        auto& slot = tape::customSlot (twoTrack);
        const int k = twoTrack ? 1 : 0, v = slot.version.load();
        if (seen[k] != v)
        {
            seen[k] = v;
            const int look = slot.parts.look;
            skins[k] = twoTrack ? master (look == tape::customMachine ? 0 : look) : multitrack (look == tape::customMachine ? 0 : look);
            names[k] = slot.get().label;
            skins[k].brand = "";
            skins[k].model = names[k].c_str();
        }
        return skins[k];
    }

    static const MachineSkin& multitrack (int i)
    {
        if (i == tape::customMachine) return custom (false);
        using C = juce::Colour;
        static const MachineSkin s[] = {
            // Studer A800: brushed-silver deck on an anthracite cabinet, dark keys with orange lamps,
            // red LED locator; anthracite meter bridge of amber-backlit VU meters.
            { "STUDER", "A800", C (0xffbfc2c3), C (0xffa3a6a8), C (0xff2d3033), C (0xff1b1d1f), C (0xff4c5055), true,
              Keys::square, C (0xff3a3d40), C (0xffe9ecef),
              Counter::redLed, C (0xffff3b2e), C (0xff120605),
              Meter::vu, C (0xfffbe3a2), C (0xffe8b04c), C (0xff1d1a14), C (0xffc0392b), C (0xff23262a), C (0xff1c1f22), C (0xffe9ecef), C (0xff1d1a14),
              C (0xff2e3134), C (0xff26292c), C (0xff45494d),
              C (0xff1b1d1f), C (0xffd8dcdf) },
            // MCI JH-24: warm taupe-brown panels, small colour-coded square keys, red LED autolocator;
            // taupe meter bridge of white-faced VU meters.
            { "MCI", "JH-24", C (0xff6f675c), C (0xff5c554b), C (0xff3f3a33), C (0xffefe9dc), C (0xffc4bba9), false,
              Keys::coloured, C (0xffe7e2d6), C (0xff221f1a),
              Counter::redLed, C (0xffff3326), C (0xff1a0907),
              Meter::vu, C (0xfffcfbf6), C (0xffeceadf), C (0xff15171a), C (0xffd0312d), C (0xff3f3a33), C (0xff4a443b), C (0xffefe9dc), C (0xff15171a),
              C (0xff6a6257), C (0xff5f584e), C (0xff4a443b),
              C (0xff2e2a24), C (0xffefe9dc) },
            // Ampex MM1200: off-white deck, illuminated push buttons, red LED timer;
            // black meter strip of warm, backlit VU meters.
            { "AMPEX", "MM1200", C (0xffe4e1d8), C (0xffd1cdc2), C (0xffa8a396), C (0xff222222), C (0xff6e6a60), false,
              Keys::illuminated, C (0xff2a2b2d), C (0xfff0f0ec),
              Counter::redLed, C (0xffff3b2e), C (0xff140605),
              Meter::vu, C (0xfffbe3a2), C (0xffe6ad48), C (0xff1d1a14), C (0xffb3261e), C (0xff141414), C (0xff1a1a1a), C (0xfff0e6cc), C (0xff1d1a14),
              C (0xff1a1a1a), C (0xff141414), C (0xff2e2e2e),
              C (0xff1a1a1a), C (0xffe4e1d8) },
            // Otari MTR-90: off-white cabinet, dark grey transport strip with amber-lamp keys, red LED
            // counter; black meter panel of warm, backlit VU meters.
            { "OTARI", "MTR-90", C (0xff3c3e41), C (0xff303235), C (0xffb9b6ad), C (0xffeceae4), C (0xffa4a29b), false,
              Keys::square, C (0xff505357), C (0xfff2f2f0),
              Counter::redLed, C (0xffff3b2e), C (0xff140605),
              Meter::vu, C (0xfffbe5a8), C (0xffe9b456), C (0xff1d1a14), C (0xffc0392b), C (0xff0f0f0f), C (0xff141414), C (0xffe9e6dc), C (0xff1d1a14),
              C (0xff111111), C (0xff0c0c0c), C (0xff2a2a2a),
              C (0xffdedbd2), C (0xff2a2a2a) },
            // Studer J37: light grey hammertone, ivory push keys with an orange record key and an
            // amber-lit key when engaged, mechanical counter. The J37 had no meters of its own -
            // Abbey Road read levels on the EMI desk's PPMs: black faces, white marks 1-7.
            { "STUDER", "J37", C (0xffa2a49e), C (0xff8e908a), C (0xff6c6e69), C (0xff1c1d1b), C (0xff4a4c48), false,
              Keys::ivory, C (0xfff1ead6), C (0xff1c1d1b),
              Counter::drum, C (0xfff3eedc), C (0xff121212),
              Meter::ppm, C (0xff151515), C (0xff0b0b0b), C (0xfff2f2ee), C (0xfff2f2ee), C (0xff5a5c58), C (0xff2a2b29), C (0xfff1ead6), C (0xfff5f5f0),
              C (0xff8e908a), C (0xff80827c), C (0xff6c6e69),
              C (0xff1c1d1b), C (0xffe6e0cc) },
            // 3M M23: pale grey, a dark blue-grey front panel, light grey keys, mechanical counter;
            // pale grey electronics drawers each with an amber-backlit VU meter.
            { "3M", "M23", C (0xff3e4f5b), C (0xff33424d), C (0xffb8bab6), C (0xffe9ecee), C (0xffa9b4bc), false,
              Keys::cream, C (0xffd9dbd8), C (0xff1e2226),
              Counter::drum, C (0xfff1f1ee), C (0xff101010),
              Meter::vu, C (0xfffbe3a2), C (0xffe6ad48), C (0xff1d1a14), C (0xffb3261e), C (0xff9a9c98), C (0xffb4b6b2), C (0xff1e2226), C (0xff1d1a14),
              C (0xffc6c7c3), C (0xffb4b6b2), C (0xff9a9c98),
              C (0xffc6c7c3), C (0xff1e2226) },
            // No machine (bit-perfect): Hawthorne's own deck
            { "HAWTHORNE", "BIT-PERFECT", C (0xff252523), C (0xff1f1f1d), C (0xff3c3a35), C (0xffe8e2d0), C (0xff8a857a), false,
              Keys::square, C (0xff302f2c), C (0xffe8e2d0),
              Counter::amberLed, C (0xffd9a521), C (0xff0e0e0d),
              Meter::vu, C (0xfff7e9bc), C (0xffe6c56a), C (0xff1d1a14), C (0xffc0392b), C (0xff0e0e0d), C (0xff151513), C (0xffd9a521), C (0xff1d1a14),
              C (0xff1b1b1a), C (0xff121211), C (0xff3c3a35),
              C (0xff0e0e0d), C (0xffd9a521) },
            // Scully 280: grey-green cabinet, black transport panel, chrome push keys, drum counter;
            // a row of cream-faced VU meters in a grey panel.
            { "SCULLY", "280", C (0xff2a2c2b), C (0xff222423), C (0xff6d736f), C (0xffe8e6df), C (0xff9aa09b), false,
              Keys::chrome, C (0xffcfd2d4), C (0xff1b1d1f),
              Counter::drum, C (0xfff3eedc), C (0xff121212),
              Meter::vu, C (0xfff8ecc8), C (0xffe9cf8a), C (0xff1d1a14), C (0xffb3261e), C (0xff5d625f), C (0xff6d736f), C (0xffe8e6df), C (0xff1d1a14),
              C (0xff7c837e), C (0xff6d736f), C (0xff5d625f),
              C (0xff1b1d1f), C (0xffd8dcdf) },
            // 3M M79: warm grey cabinet, black front, illuminated keys, red LED counter;
            // black meter bridge with amber VU meters.
            { "3M", "M79", C (0xff8b8a84), C (0xff7a7973), C (0xff4a4945), C (0xff141414), C (0xff3b3a36), false,
              Keys::illuminated, C (0xff2b2b2b), C (0xfff0f0ec),
              Counter::redLed, C (0xffff3b2e), C (0xff140605),
              Meter::vu, C (0xfffbe3a2), C (0xffe6ad48), C (0xff1d1a14), C (0xffb3261e), C (0xff111111), C (0xff181818), C (0xfff0e6cc), C (0xff1d1a14),
              C (0xff161616), C (0xff111111), C (0xff2a2a2a),
              C (0xff141414), C (0xffe6e3da) },
            // Stephens 821B: dark walnut-brown and black, square keys, red LED counter;
            // black meter bridge with white-faced VU meters.
            { "STEPHENS", "821B", C (0xff3b2e24), C (0xff30251d), C (0xff1a1410), C (0xffeee7da), C (0xffb3a593), false,
              Keys::square, C (0xff1e1b18), C (0xffeee7da),
              Counter::redLed, C (0xffff3b2e), C (0xff140605),
              Meter::vu, C (0xfffcfbf6), C (0xffeceadf), C (0xff15171a), C (0xffd0312d), C (0xff121212), C (0xff1a1a1a), C (0xffeee7da), C (0xff15171a),
              C (0xff161210), C (0xff100d0b), C (0xff2c241d),
              C (0xff161210), C (0xffd9c9a8) },
            // Tascam 80-8: silver-grey brushed front, black keys, mechanical counter;
            // black meter strip with small backlit VU meters.
            { "TASCAM", "80-8", C (0xffc9cbcc), C (0xffb3b5b6), C (0xff7d8083), C (0xff1b1d1f), C (0xff55595d), true,
              Keys::square, C (0xff26282a), C (0xffeef0f2),
              Counter::drum, C (0xfff3eedc), C (0xff121212),
              Meter::vu, C (0xfffbe5a8), C (0xffe9b456), C (0xff1d1a14), C (0xffc0392b), C (0xff141414), C (0xff1b1b1b), C (0xffe9e6dc), C (0xff1d1a14),
              C (0xff1a1a1a), C (0xff141414), C (0xff2e2e2e),
              C (0xff1a1a1a), C (0xffd9dbdc) },
            // Ampex 300-3: Ampex battleship-grey hammertone console, black bakelite keys; a rack of valve
            // electronics, each with a cream-faced VU meter. No counter of its own (a drum stands in).
            { "AMPEX", "300-3", C (0xff7d8285), C (0xff6c7174), C (0xff4a4e51), C (0xff141618), C (0xff3a3e41), false,
              Keys::bakelite, C (0xff1b1a18), C (0xffeee6cf),
              Counter::drum, C (0xfff3eedc), C (0xff121212),
              Meter::vu, C (0xfff9e3ae), C (0xffe9bf62), C (0xff1d1a14), C (0xffa8231b), C (0xff5d6164), C (0xff4a4e51), C (0xffeee6cf), C (0xff1d1a14),
              C (0xff6c7174), C (0xff5d6164), C (0xff4a4e51),
              C (0xff1b1a18), C (0xffd9d9d4) },
            // Ampex 300-8: the same Ampex grey, with eight valve record/play drawers and their VUs.
            { "AMPEX", "300-8", C (0xff7d8285), C (0xff6c7174), C (0xff4a4e51), C (0xff141618), C (0xff3a3e41), false,
              Keys::bakelite, C (0xff1b1a18), C (0xffeee6cf),
              Counter::drum, C (0xfff3eedc), C (0xff121212),
              Meter::vu, C (0xfff9e3ae), C (0xffe9bf62), C (0xff1d1a14), C (0xffa8231b), C (0xff5d6164), C (0xff4a4e51), C (0xffeee6cf), C (0xff1d1a14),
              C (0xff595e61), C (0xff4f5457), C (0xff3f4346),
              C (0xff1b1a18), C (0xffd9d9d4) },
            // 3M M56: 3M's grey-blue cabinet, illuminated keys, a mechanical counter; cream VUs.
            { "3M", "M56", C (0xff56636b), C (0xff4a565d), C (0xffa7adb1), C (0xffe9ecee), C (0xffa9b4bc), false,
              Keys::illuminated, C (0xff2b2b2b), C (0xfff0f0ec),
              Counter::drum, C (0xfff3eedc), C (0xff121212),
              Meter::vu, C (0xfffbe3a2), C (0xffe6ad48), C (0xff1d1a14), C (0xffb3261e), C (0xff111111), C (0xff181818), C (0xfff0e6cc), C (0xff1d1a14),
              C (0xff2a3136), C (0xff222a2e), C (0xff3a444a),
              C (0xff1c2226), C (0xffe6e3da) },
            // Telefunken M15A: pale grey-blue German cabinet, ivory keys, a red LED counter; peak meters.
            { "TELEFUNKEN", "M15A", C (0xffb7c0c4), C (0xffa4adb1), C (0xff7b8488), C (0xff1a1f22), C (0xff4a5458), false,
              Keys::ivory, C (0xfff1ead6), C (0xff1a1f22),
              Counter::redLed, C (0xffff3b2e), C (0xff140605),
              Meter::ppm, C (0xff151515), C (0xff0b0b0b), C (0xfff2f2ee), C (0xfff2f2ee), C (0xff5c666a), C (0xff2a2f31), C (0xfff1ead6), C (0xfff5f5f0),
              C (0xff8e979b), C (0xff838c90), C (0xff6b7478),
              C (0xff1a1f22), C (0xffe6ebed) },
            // Sony APR-24: light grey 80s cabinet, square grey keys, a green fluorescent locator; LED bar meters.
            { "SONY", "APR-24", C (0xffc8c9c6), C (0xffb6b7b4), C (0xff6d6e6b), C (0xff1b1c1d), C (0xff55575a), false,
              Keys::square, C (0xff5a5c5f), C (0xffeef0f2),
              Counter::greenVfd, C (0xff6dfbd9), C (0xff06110f),
              Meter::ledBar, C (0xff0c0d0e), C (0xff0a0b0c), C (0xff6dfbd9), C (0xffff4a3a), C (0xff2a2c2e), C (0xff1a1b1c), C (0xffd9dbdc), C (0xff6dfbd9),
              C (0xff2a2c2e), C (0xff222426), C (0xff3a3c3e),
              C (0xff1b1c1d), C (0xffd9dbdc) },
            // Alesis ADAT: a black 3U box, small black keys, a green fluorescent display with its bar meters.
            { "ALESIS", "ADAT", C (0xff222324), C (0xff1b1c1d), C (0xff4a4c4e), C (0xffe5e7e8), C (0xff8c9094), false,
              Keys::square, C (0xff2e3032), C (0xffe5e7e8),
              Counter::greenVfd, C (0xff6dfbd9), C (0xff06110f),
              Meter::ledBar, C (0xff0a0b0c), C (0xff07080a), C (0xff6dfbd9), C (0xffff4a3a), C (0xff1a1b1c), C (0xff141516), C (0xffd9dbdc), C (0xff6dfbd9),
              C (0xff1a1b1c), C (0xff141516), C (0xff2a2b2c),
              C (0xff141516), C (0xffd9dbdc) },
            // Tascam DA-88: a black 4U box, grey keys, an amber display and its bar meters.
            { "TASCAM", "DA-88", C (0xff1e1f20), C (0xff18191a), C (0xff45474a), C (0xffe6e7e8), C (0xff8d9094), false,
              Keys::square, C (0xff3a3c3f), C (0xffe6e7e8),
              Counter::amberLed, C (0xffffa53a), C (0xff140b04),
              Meter::ledBar, C (0xff0a0b0c), C (0xff07080a), C (0xffffa53a), C (0xffff4a3a), C (0xff1a1b1c), C (0xff141516), C (0xffd9dbdc), C (0xffffa53a),
              C (0xff1a1b1c), C (0xff141516), C (0xff2a2b2c),
              C (0xff141516), C (0xffd9dbdc) },
            // Lyrec: a Danish grey studio deck, black bakelite keys, a drum counter, cream VUs
            { "LYREC", "TWIN-TRACK", C (0xff8c9192), C (0xff7a7f80), C (0xff4e5354), C (0xff16191a), C (0xff3d4243), false,
              Keys::bakelite, C (0xff1b1a18), C (0xffeee6cf), Counter::drum, C (0xfff3eedc), C (0xff121212),
              Meter::vu, C (0xfff9e3ae), C (0xffe9bf62), C (0xff1d1a14), C (0xffa8231b), C (0xff6a6f70), C (0xff4e5354), C (0xffeee6cf), C (0xff1d1a14),
              C (0xff7a7f80), C (0xff6a6f70), C (0xff4e5354), C (0xff1b1a18), C (0xffd9d9d4) },
        };
        return s[juce::jlimit (0, tape::numMultitrackMachines - 1, i)];
    }

    /** The master meters, after the 2-track machine. */
    static const MachineSkin& master (int i)
    {
        if (i == tape::customMachine) return custom (true);
        using C = juce::Colour;
        static const MachineSkin s[] = {
            // Ampex ATR-102: black meter panel, orange-backlit VU meters
            { "AMPEX", "ATR-102", C (0xffe2d9c2), C (0xffcfc5ab), C (0xff1a1a1a), C (0xff1a1a1a), C (0xff6a634f), false,
              Keys::cream, C (0xffeee3c6), C (0xff1a1a1a), Counter::redLed, C (0xffff3b2e), C (0xff120605),
              Meter::vu, C (0xfffcd78a), C (0xffeea23a), C (0xff1d1a14), C (0xffb3261e), C (0xff141414), C (0xff1a1a1a), C (0xffeee3c6), C (0xff1d1a14),
              C (0xff1a1a1a), C (0xff141414), C (0xff333333), C (0xff1a1a1a), C (0xffeee3c6) },
            // Studer A80: black modules, pale cream VU faces
            { "STUDER", "A80", C (0xffbfc2c3), C (0xffa3a6a8), C (0xff2d3033), C (0xff1b1d1f), C (0xff4c5055), true,
              Keys::square, C (0xff2f3337), C (0xffeef0f2), Counter::redLed, C (0xffff3b2e), C (0xff120605),
              Meter::vu, C (0xfffaf4dc), C (0xffece2bf), C (0xff15171a), C (0xffc0392b), C (0xff1c1e21), C (0xff1f2225), C (0xffeef0f2), C (0xff15171a),
              C (0xff222528), C (0xff1c1e21), C (0xff3a3e42), C (0xff1e2124), C (0xffeef0f2) },
            // Otari MTR-12: light grey, white-faced VU meters
            { "OTARI", "MTR-12", C (0xffd8d6d0), C (0xffc5c2bb), C (0xff9e9b93), C (0xff222222), C (0xff6e6a60), false,
              Keys::coloured, C (0xffe6e4de), C (0xff222222), Counter::redLed, C (0xffff3b2e), C (0xff140605),
              Meter::vu, C (0xfffcfbf6), C (0xffeceadf), C (0xff15171a), C (0xffd0312d), C (0xff3a3a3a), C (0xff2c2c2c), C (0xfff2f2f0), C (0xff15171a),
              C (0xffc5c2bb), C (0xffb5b2ab), C (0xff9e9b93), C (0xff2c2c2c), C (0xffdedbd2) },
            // Ampex 351: brushed-aluminium valve electronics, cream VU faces
            { "AMPEX", "351", C (0xffc4c5c1), C (0xffadaeaa), C (0xff1b1b1b), C (0xff1b1b1b), C (0xff4f504c), true,
              Keys::bakelite, C (0xff1b1a18), C (0xffeee6cf), Counter::drum, C (0xfff3eedc), C (0xff121212),
              Meter::vu, C (0xfff9e3ae), C (0xffe9bf62), C (0xff1d1a14), C (0xffa8231b), C (0xff9fa09c), C (0xff1b1b1b), C (0xffeee6cf), C (0xff1d1a14),
              C (0xff1b1b1b), C (0xff141414), C (0xff333333), C (0xff1b1b1b), C (0xffd9d9d4) },
            // EMI BTR2: EMI sage green, black-faced meter
            { "EMI", "BTR2", C (0xff8ea692), C (0xff7b927f), C (0xff5a6e5e), C (0xff1a1f1b), C (0xff3d4a40), false,
              Keys::bakelite, C (0xff1b1a18), C (0xffeee6cf), Counter::drum, C (0xfff3eedc), C (0xff121212),
              Meter::ppm, C (0xff151515), C (0xff0b0b0b), C (0xfff2f2ee), C (0xfff2f2ee), C (0xff2a2f2b), C (0xff1c201d), C (0xffe6e0cc), C (0xfff5f5f0),
              C (0xff7b927f), C (0xff6e8572), C (0xff5a6e5e), C (0xff1c201d), C (0xffd9e0d6) },
            // No machine (bit-perfect): Hawthorne's own deck
            { "HAWTHORNE", "BIT-PERFECT", C (0xff252523), C (0xff1f1f1d), C (0xff3c3a35), C (0xffe8e2d0), C (0xff8a857a), false,
              Keys::square, C (0xff302f2c), C (0xffe8e2d0),
              Counter::amberLed, C (0xffd9a521), C (0xff0e0e0d),
              Meter::vu, C (0xfff7e9bc), C (0xffe6c56a), C (0xff1d1a14), C (0xffc0392b), C (0xff0e0e0d), C (0xff151513), C (0xffd9a521), C (0xff1d1a14),
              C (0xff1b1b1a), C (0xff121211), C (0xff3c3a35),
              C (0xff0e0e0d), C (0xffd9a521) },
            // Ampex AG-440: grey cabinet, black panel, cream keys, drum counter; cream-faced VUs
            { "AMPEX", "AG-440", C (0xff9a9b97), C (0xff878884), C (0xff3a3b38), C (0xff1a1a1a), C (0xff4f504c), false,
              Keys::cream, C (0xffeee3c6), C (0xff1a1a1a), Counter::drum, C (0xfff3eedc), C (0xff121212),
              Meter::vu, C (0xfff9e3ae), C (0xffe9bf62), C (0xff1d1a14), C (0xffa8231b), C (0xff2a2a2a), C (0xff1f1f1f), C (0xffeee6cf), C (0xff1d1a14),
              C (0xff2a2a2a), C (0xff1f1f1f), C (0xff3a3a3a), C (0xff1f1f1f), C (0xffeee6cf) },
            // Scully 280: grey-green with chrome keys; cream VUs
            { "SCULLY", "280", C (0xff2a2c2b), C (0xff222423), C (0xff6d736f), C (0xffe8e6df), C (0xff9aa09b), false,
              Keys::chrome, C (0xffcfd2d4), C (0xff1b1d1f), Counter::drum, C (0xfff3eedc), C (0xff121212),
              Meter::vu, C (0xfff8ecc8), C (0xffe9cf8a), C (0xff1d1a14), C (0xffb3261e), C (0xff5d625f), C (0xff6d736f), C (0xffe8e6df), C (0xff1d1a14),
              C (0xff7c837e), C (0xff6d736f), C (0xff5d625f), C (0xff1b1d1f), C (0xffd8dcdf) },
            // Studer A810: light grey, dark keys, green VFD counter; backlit VUs
            { "STUDER", "A810", C (0xffcfd1d1), C (0xffbcbebe), C (0xff8a8d8e), C (0xff1b1d1f), C (0xff4c5055), false,
              Keys::square, C (0xff3a3d40), C (0xffe9ecef), Counter::greenVfd, C (0xff7ff5c8), C (0xff071210),
              Meter::vu, C (0xfffbe3a2), C (0xffe8b04c), C (0xff1d1a14), C (0xffc0392b), C (0xff23262a), C (0xff1c1f22), C (0xffe9ecef), C (0xff1d1a14),
              C (0xff2e3134), C (0xff26292c), C (0xff45494d), C (0xff1b1d1f), C (0xffd8dcdf) },
            // Revox A77: brushed silver and black, grey keys, drum counter; small backlit VUs
            { "REVOX", "A77", C (0xffc4c6c7), C (0xffafb1b2), C (0xff2a2b2d), C (0xff1b1d1f), C (0xff55595d), true,
              Keys::square, C (0xff8c8f92), C (0xff111111), Counter::drum, C (0xfff3eedc), C (0xff121212),
              Meter::vu, C (0xfff7e6b4), C (0xffe6c070), C (0xff1d1a14), C (0xffc0392b), C (0xff1a1a1a), C (0xff141414), C (0xffe9e6dc), C (0xff1d1a14),
              C (0xff1a1a1a), C (0xff141414), C (0xff2e2e2e), C (0xff1a1a1a), C (0xffd9dbdc) },
            // Ampex 300: battleship grey, black bakelite keys, cream VU on the valve electronics
            { "AMPEX", "300", C (0xff7d8285), C (0xff6c7174), C (0xff4a4e51), C (0xff141618), C (0xff3a3e41), false,
              Keys::bakelite, C (0xff1b1a18), C (0xffeee6cf), Counter::drum, C (0xfff3eedc), C (0xff121212),
              Meter::vu, C (0xfff9e3ae), C (0xffe9bf62), C (0xff1d1a14), C (0xffa8231b), C (0xff5d6164), C (0xff4a4e51), C (0xffeee6cf), C (0xff1d1a14),
              C (0xff6c7174), C (0xff5d6164), C (0xff4a4e51), C (0xff1b1a18), C (0xffd9d9d4) },
            // Telefunken M5: pale grey-blue German studio cabinet, ivory keys, a black-faced peak meter
            { "TELEFUNKEN", "M5", C (0xffb7c0c4), C (0xffa4adb1), C (0xff7b8488), C (0xff1a1f22), C (0xff4a5458), false,
              Keys::ivory, C (0xfff1ead6), C (0xff1a1f22), Counter::drum, C (0xfff3eedc), C (0xff121212),
              Meter::ppm, C (0xff151515), C (0xff0b0b0b), C (0xfff2f2ee), C (0xfff2f2ee), C (0xff5c666a), C (0xff2a2f31), C (0xfff1ead6), C (0xfff5f5f0),
              C (0xffa4adb1), C (0xff98a1a5), C (0xff7b8488), C (0xff1a1f22), C (0xffe6ebed) },
            // Telefunken M15A: the same German grey-blue, ivory keys, peak meters
            { "TELEFUNKEN", "M15A", C (0xffb7c0c4), C (0xffa4adb1), C (0xff7b8488), C (0xff1a1f22), C (0xff4a5458), false,
              Keys::ivory, C (0xfff1ead6), C (0xff1a1f22), Counter::redLed, C (0xffff3b2e), C (0xff140605),
              Meter::ppm, C (0xff151515), C (0xff0b0b0b), C (0xfff2f2ee), C (0xfff2f2ee), C (0xff5c666a), C (0xff2a2f31), C (0xfff1ead6), C (0xfff5f5f0),
              C (0xffa4adb1), C (0xff98a1a5), C (0xff7b8488), C (0xff1a1f22), C (0xffe6ebed) },
            // EMI TR51: EMI green-grey, black bakelite keys, a black-faced PPM
            { "EMI", "TR51", C (0xff7f9884), C (0xff6e8573), C (0xff4f6253), C (0xff151a16), C (0xff36443a), false,
              Keys::bakelite, C (0xff1b1a18), C (0xffeee6cf), Counter::drum, C (0xfff3eedc), C (0xff121212),
              Meter::ppm, C (0xff151515), C (0xff0b0b0b), C (0xfff2f2ee), C (0xfff2f2ee), C (0xff27302a), C (0xff1a201c), C (0xffe6e0cc), C (0xfff5f5f0),
              C (0xff6e8573), C (0xff62786a), C (0xff4f6253), C (0xff1a201c), C (0xffd9e0d6) },
        };
        return s[juce::jlimit (0, tape::numMasterMachines - 1, i)];
    }

    /** Meters: 0 = as the machine had them (auto), 1 = always VU, 2 = always PPM (SETTINGS). */
    static int& meterChoice() { static int m = 0; return m; }

    /** A skin with the meter style chosen in SETTINGS applied. */
    static MachineSkin forMeters (const MachineSkin& base, int choice = -1)
    {
        auto s = base;
        if (choice < 0) choice = meterChoice();
        // Keep the machine's own face (colours, lighting, needle); only the scale and the
        // ballistics change.
        if (choice == 1 && s.meter != Meter::vu)
        {
            s.meter = Meter::vu;
            if (s.meterRed == s.meterInk) s.meterRed = juce::Colour (0xffe0503c);   // a red zone that shows on a dark face
        }
        else if (choice == 2 && s.meter != Meter::ppm)
            s.meter = Meter::ppm;
        return s;
    }

    // The skins in use (set when the reel or its machines change)
    static const MachineSkin*& currentPtr()       { static const MachineSkin* p = &multitrack (0); return p; }
    static const MachineSkin*& currentMasterPtr() { static const MachineSkin* p = &master (0); return p; }
    static const MachineSkin& current()           { return *currentPtr(); }
    static const MachineSkin& currentMaster()     { return *currentMasterPtr(); }
    static void select (int multitrackMachine, int masterMachine)
    {
        currentPtr() = &multitrack (multitrackMachine);
        currentMasterPtr() = &master (masterMachine);
    }
};

} // namespace hawthorne
