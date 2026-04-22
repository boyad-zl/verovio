#ifndef __VRV_JPW_PITCH_CONVERT_H__
#define __VRV_JPW_PITCH_CONVERT_H__

#include <string>

namespace vrv {

enum class JPWSolmizationMode {
    MovableDoMajor = 0,
    MovableDoMinor = 1
};

enum class JPWSpellingPreference {
    AutoByKey = 0,
    PreferSharps = 1,
    PreferFlats = 2
};

struct JPWFixedPitch {
    char m_pname = 'c';
    int m_oct = 4;
    int m_accidAlter = 0;
    int m_midi = 60;
};

bool ConvertSolmizationToFixedPitch(const std::string &keyName, int scaleDegree, int accidentalAlter, int octaveShift,
    JPWSolmizationMode mode, JPWSpellingPreference spellingPreference, JPWFixedPitch &outPitch, std::string *error);

}

#endif
