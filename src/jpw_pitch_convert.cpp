#include "jpw_pitch_convert.h"

#include <array>
#include <cctype>
#include <unordered_map>

namespace vrv {

namespace {

struct KeyInfo {
    int m_tonicPc = 0;
    int m_fifths = 0;
};

std::string TrimUpper(const std::string &value)
{
    size_t begin = 0;
    while (begin < value.size() && std::isspace(static_cast<unsigned char>(value.at(begin))) != 0) {
        ++begin;
    }
    size_t end = value.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(value.at(end - 1))) != 0) {
        --end;
    }
    std::string out;
    out.reserve(end - begin);
    for (size_t i = begin; i < end; ++i) {
        out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(value.at(i)))));
    }
    return out;
}

bool ParseKeyInfo(const std::string &keyName, KeyInfo &out)
{
    static const std::unordered_map<std::string, KeyInfo> kMajorKeys = {
        {"CB", {11, -7}}, {"GB", {6, -6}}, {"DB", {1, -5}}, {"AB", {8, -4}}, {"EB", {3, -3}}, {"BB", {10, -2}},
        {"F", {5, -1}},   {"C", {0, 0}},   {"G", {7, 1}},   {"D", {2, 2}},   {"A", {9, 3}},   {"E", {4, 4}},
        {"B", {11, 5}},   {"F#", {6, 6}},  {"C#", {1, 7}},
    };
    const std::string normalized = TrimUpper(keyName);
    const auto it = kMajorKeys.find(normalized);
    if (it == kMajorKeys.end()) {
        return false;
    }
    out = it->second;
    return true;
}

int PositiveMod(int value, int modBase)
{
    const int v = value % modBase;
    return (v < 0) ? (v + modBase) : v;
}

int FloorDiv(int value, int divisor)
{
    int quotient = value / divisor;
    const int remainder = value % divisor;
    if ((remainder != 0) && ((remainder < 0) != (divisor < 0))) {
        --quotient;
    }
    return quotient;
}

void SpellByPreference(int pc, bool preferSharps, char &pname, int &accidAlter)
{
    static const std::array<std::pair<char, int>, 12> kSharpSpell = {{{'c', 0}, {'c', 1}, {'d', 0}, {'d', 1}, {'e', 0},
        {'f', 0}, {'f', 1}, {'g', 0}, {'g', 1}, {'a', 0}, {'a', 1}, {'b', 0}}};
    static const std::array<std::pair<char, int>, 12> kFlatSpell = {{{'c', 0}, {'d', -1}, {'d', 0}, {'e', -1}, {'e', 0},
        {'f', 0}, {'g', -1}, {'g', 0}, {'a', -1}, {'a', 0}, {'b', -1}, {'b', 0}}};

    const auto &entry = preferSharps ? kSharpSpell.at(static_cast<size_t>(pc)) : kFlatSpell.at(static_cast<size_t>(pc));
    pname = entry.first;
    accidAlter = entry.second;
}

}

bool ConvertSolmizationToFixedPitch(const std::string &keyName, int scaleDegree, int accidentalAlter, int octaveShift,
    JPWSolmizationMode mode, JPWSpellingPreference spellingPreference, JPWFixedPitch &outPitch, std::string *error)
{
    if (scaleDegree < 1 || scaleDegree > 7) {
        if (error != nullptr) {
            *error = "scaleDegree out of range";
        }
        return false;
    }
    if (accidentalAlter < -2 || accidentalAlter > 2) {
        if (error != nullptr) {
            *error = "accidentalAlter out of range";
        }
        return false;
    }
    if (octaveShift % 12 != 0) {
        if (error != nullptr) {
            *error = "octaveShift must be 12n";
        }
        return false;
    }

    KeyInfo keyInfo;
    if (!ParseKeyInfo(keyName, keyInfo)) {
        if (error != nullptr) {
            *error = "unsupported key";
        }
        return false;
    }

    static const std::array<int, 7> kMajorOffsets = {{0, 2, 4, 5, 7, 9, 11}};
    static const std::array<int, 7> kMinorOffsets = {{0, 2, 3, 5, 7, 8, 10}};
    const auto &offsets = (mode == JPWSolmizationMode::MovableDoMinor) ? kMinorOffsets : kMajorOffsets;

    const int tonicMidiAt4 = 60 + keyInfo.m_tonicPc;
    const int midi = tonicMidiAt4 + offsets.at(static_cast<size_t>(scaleDegree - 1)) + accidentalAlter + octaveShift;
    const int pc = PositiveMod(midi, 12);
    const int oct = FloorDiv(midi, 12) - 1;

    bool preferSharps = true;
    if (spellingPreference == JPWSpellingPreference::PreferSharps) {
        preferSharps = true;
    }
    else if (spellingPreference == JPWSpellingPreference::PreferFlats) {
        preferSharps = false;
    }
    else {
        preferSharps = (keyInfo.m_fifths >= 0);
    }

    char pname = 'c';
    int pitchAccidAlter = 0;
    SpellByPreference(pc, preferSharps, pname, pitchAccidAlter);

    outPitch.m_pname = pname;
    outPitch.m_oct = oct;
    outPitch.m_accidAlter = pitchAccidAlter;
    outPitch.m_midi = midi;
    if (error != nullptr) {
        error->clear();
    }
    return true;
}

}
