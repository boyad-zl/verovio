/////////////////////////////////////////////////////////////////////////////
// Name:        iojpwabc_doc.cpp
// Author:      Verovio contributors
// Created:     2026
// Copyright (c) Authors and others. All rights reserved.
/////////////////////////////////////////////////////////////////////////////
//
// MEI 文档构建阶段（解析流水线第 17 步）。
//
// 本文件实现两个顶层成员方法：
//
//   BuildMinimalDoc
//     将 ParsedDocument 中的语义产物（事件流、Attachment 绑定、Words 歌词块）
//     逐小节映射为 Verovio Doc 对象树（Score/Measure/Staff/Layer），
//     最终可通过 MEIOutput::Export 导出 MEI XML。
//     执行路径：默认路径（m_useSemanticExport=false）。
//
//   BuildDocFromSemanticGraph
//     基于 MeasureGraph / BeamGroup / EndingRange 的纯语义导出。
//     试验性路径，通过环境变量 JPWABC_SEMANTIC_EXPORT=1 或
//     m_useSemanticExport=true 启用。
//
// 匿名命名空间中包含与 iojpwabc.cpp 完全相同的工具函数集合（anonymous
// namespace 拥有 TU 内部链接，不产生 ODR 冲突）。如需修改工具函数，
// 两个文件需同步更新。
/////////////////////////////////////////////////////////////////////////////

#include "iojpwabc.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <numeric>
#include <regex>
#include <sstream>
#include <string_view>
#include <limits>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

#include "accid.h"
#include "artic.h"
#include "beam.h"
#include "clef.h"
#include "chord.h"
#include "doc.h"
#include "dir.h"
#include "dynam.h"
#include "ending.h"
#include "expansion.h"
#if __has_include("jpw_pitch_convert.h")
#include "jpw_pitch_convert.h"
#define VRV_HAS_JPW_PITCH_CONVERT 1
#else
#define VRV_HAS_JPW_PITCH_CONVERT 0
#endif
#include "grpsym.h"
#include "layer.h"
#include "mdiv.h"
#include "measure.h"
#include "metersig.h"
#include "multirest.h"
#include "mrpt.h"
#include "mordent.h"
#include "note.h"
#include "pghead.h"
#include "rest.h"
#include "rend.h"
#include "score.h"
#include "section.h"
#include "slur.h"
#include "staff.h"
#include "staffdef.h"
#include "staffgrp.h"
#include "syl.h"
#include "tuplet.h"
#include "tempo.h"
#include "text.h"
#include "tie.h"
#include "trill.h"
#include "keysig.h"
#include "verse.h"
#include "vrv.h"


namespace vrv {

using VEK = VoiceEventKind;

static const char *VoiceEventKindToString(VoiceEventKind k)
{
    switch (k) {
        case VEK::Barline: return "barline";
        case VEK::RepeatStart: return "repeat_start";
        case VEK::RepeatEnd: return "repeat_end";
        case VEK::RepeatBoth: return "repeat_both";
        case VEK::TupletStart: return "tuplet_start";
        case VEK::GracePrefix: return "grace_prefix";
        case VEK::GraceSuffix: return "grace_suffix";
        case VEK::OverlaySegment: return "overlay_segment";
        case VEK::Control: return "control";
        case VEK::TimingControl: return "timing_control";
        case VEK::LineBreakDirective: return "line_break_directive";
        case VEK::Directive: return "directive";
        case VEK::Group: return "group";
        case VEK::EndingStart: return "ending_start";
        case VEK::EndingEnd: return "ending_end";
        case VEK::EndingLabel: return "ending_label";
        case VEK::MeterDirective: return "meter_directive";
        case VEK::NoteSymbol: return "note_symbol";
        case VEK::RestSymbol: return "rest_symbol";
        case VEK::OtherSymbol: return "other_symbol";
        case VEK::Marker: return "marker";
        default: return "unknown";
    }
}

static VoiceEventKind VoiceEventKindFromString(const std::string &s)
{
    if (s == "barline") return VEK::Barline;
    if (s == "repeat_start") return VEK::RepeatStart;
    if (s == "repeat_end") return VEK::RepeatEnd;
    if (s == "repeat_both") return VEK::RepeatBoth;
    if (s == "tuplet_start") return VEK::TupletStart;
    if (s == "grace_prefix") return VEK::GracePrefix;
    if (s == "grace_suffix") return VEK::GraceSuffix;
    if (s == "overlay_segment") return VEK::OverlaySegment;
    if (s == "control") return VEK::Control;
    if (s == "timing_control") return VEK::TimingControl;
    if (s == "line_break_directive") return VEK::LineBreakDirective;
    if (s == "directive") return VEK::Directive;
    if (s == "group") return VEK::Group;
    if (s == "ending_start") return VEK::EndingStart;
    if (s == "ending_end") return VEK::EndingEnd;
    if (s == "ending_label") return VEK::EndingLabel;
    if (s == "meter_directive") return VEK::MeterDirective;
    if (s == "note_symbol") return VEK::NoteSymbol;
    if (s == "rest_symbol") return VEK::RestSymbol;
    if (s == "other_symbol") return VEK::OtherSymbol;
    if (s == "marker") return VEK::Marker;
    return VEK::Unknown;
}


namespace {

// 归一化常见的 UTF-8 空白与杂质字符，避免后续语法阶段把"看不见的字符"误判为内容。
std::string NormalizeCommonWhitespaceUtf8(const std::string &value)
{
    std::string normalized;
    normalized.reserve(value.size());
    for (size_t i = 0; i < value.size();) {
        const unsigned char c0 = static_cast<unsigned char>(value.at(i));
        if (c0 == 0x00) {
            ++i;
            continue;
        }
        if (c0 == 0xC2 && i + 1 < value.size() && static_cast<unsigned char>(value.at(i + 1)) == 0xA0) {
            normalized.push_back(' ');
            i += 2;
            continue;
        }
        if (c0 == 0xE3 && i + 2 < value.size() && static_cast<unsigned char>(value.at(i + 1)) == 0x80
            && static_cast<unsigned char>(value.at(i + 2)) == 0x80) {
            normalized.push_back(' ');
            i += 3;
            continue;
        }
        if (c0 == 0xEF && i + 2 < value.size() && static_cast<unsigned char>(value.at(i + 1)) == 0xBB
            && static_cast<unsigned char>(value.at(i + 2)) == 0xBF) {
            i += 3;
            continue;
        }
        normalized.push_back(value.at(i));
        ++i;
    }
    return normalized;
}

bool IsTrimSpaceByte(unsigned char ch)
{
    return (ch == 0x00) || (std::isspace(ch) != 0);
}

std::string TrimCopy(const std::string &value)
{
    const std::string normalized = NormalizeCommonWhitespaceUtf8(value);
    size_t begin = 0;
    while (begin < normalized.size() && IsTrimSpaceByte(static_cast<unsigned char>(normalized.at(begin)))) {
        ++begin;
    }
    size_t end = normalized.size();
    while (end > begin && IsTrimSpaceByte(static_cast<unsigned char>(normalized.at(end - 1)))) {
        --end;
    }
    return normalized.substr(begin, end - begin);
}

std::vector<std::string> SplitCsvValues(const std::string &valueList)
{
    std::vector<std::string> values;
    std::string token;
    std::istringstream stream(valueList);
    while (std::getline(stream, token, ',')) {
        values.push_back(TrimCopy(token));
    }
    return values;
}

// 仅在顶层逗号处分割，支持 {..} / [..] / (..) 内部继续包含逗号。
std::vector<std::string> SplitTopLevelCsv(const std::string &valueList)
{
    std::vector<std::string> values;
    std::string token;
    int braceLevel = 0;
    int bracketLevel = 0;
    int parenLevel = 0;
    for (const char ch : valueList) {
        if (ch == ',' && braceLevel == 0 && bracketLevel == 0 && parenLevel == 0) {
            values.push_back(TrimCopy(token));
            token.clear();
            continue;
        }
        token.push_back(ch);
        if (ch == '{') {
            ++braceLevel;
        }
        else if (ch == '}') {
            --braceLevel;
        }
        else if (ch == '[') {
            ++bracketLevel;
        }
        else if (ch == ']') {
            --bracketLevel;
        }
        else if (ch == '(') {
            ++parenLevel;
        }
        else if (ch == ')') {
            --parenLevel;
        }
    }
    values.push_back(TrimCopy(token));
    return values;
}

bool ParseIntStrict(const std::string &text, int &value)
{
    static const std::regex integerRegex("^[+-]?[0-9]+$");
    if (!std::regex_match(text, integerRegex)) {
        return false;
    }
    try {
        value = std::stoi(text);
        return true;
    }
    catch (...) {
        return false;
    }
}

bool ParseDoubleStrict(const std::string &text, double &value)
{
    char *endPtr = nullptr;
    value = std::strtod(text.c_str(), &endPtr);
    return (endPtr != nullptr) && (*endPtr == '\0') && !text.empty();
}

// 解析字体样式集合，如 [BIU]；只允许 B/I/U 且不允许重复。
bool ParseFontStyleSet(const std::string &text, bool &bold, bool &italic, bool &underline)
{
    bold = false;
    italic = false;
    underline = false;

    if (text.empty()) {
        return true;
    }
    if (text == "[]") {
        return true;
    }
    if (text.size() < 3 || text.front() != '[' || text.back() != ']') {
        return false;
    }

    std::unordered_set<char> seen;
    for (size_t i = 1; i + 1 < text.size(); ++i) {
        const char ch = text.at(i);
        if (ch == ' ') {
            continue;
        }
        if (ch != 'B' && ch != 'I' && ch != 'U') {
            return false;
        }
        if (seen.contains(ch)) {
            return false;
        }
        seen.insert(ch);
        if (ch == 'B') {
            bold = true;
        }
        else if (ch == 'I') {
            italic = true;
        }
        else {
            underline = true;
        }
    }

    return true;
}

bool ParseBoolStrict(const std::string &text, bool &value)
{
    if (text == "True") {
        value = true;
        return true;
    }
    if (text == "False") {
        value = false;
        return true;
    }
    return false;
}

bool IsWrappedToken(const std::string &text, char left, char right)
{
    return (text.size() >= 2) && (text.front() == left) && (text.back() == right);
}

bool IsAttachmentBracedToken(const std::string &text, bool allowEmpty)
{
    if (!IsWrappedToken(text, '{', '}')) {
        return false;
    }
    if (allowEmpty) {
        return true;
    }
    const std::string payload = TrimCopy(text.substr(1, text.size() - 2));
    return !payload.empty();
}

bool IsAttachmentOccupyToken(const std::string &text)
{
    if (!IsWrappedToken(text, '[', ']')) {
        return false;
    }
    std::unordered_set<char> seen;
    for (size_t i = 1; i + 1 < text.size(); ++i) {
        const char ch = text.at(i);
        if (std::isspace(static_cast<unsigned char>(ch)) != 0) {
            continue;
        }
        if (ch != 'U' && ch != 'D' && ch != 'L' && ch != 'R') {
            return false;
        }
        if (seen.contains(ch)) {
            return false;
        }
        seen.insert(ch);
    }
    return true;
}

bool IsAttachmentUnicodeToken(const std::string &text)
{
    if (!IsWrappedToken(text, '{', '}')) {
        return false;
    }
    const std::string payload = TrimCopy(text.substr(1, text.size() - 2));
    if (payload.empty()) {
        return false;
    }
    static const std::regex unicodeRegex("^(\\\\x[0-9A-Fa-f]{4}|\\\\n)+$");
    return std::regex_match(payload, unicodeRegex);
}

bool IsAttachmentColorToken(const std::string &text)
{
    static const std::regex colorRegex("^\\$[0-9A-Fa-f]{6}([0-9A-Fa-f]{2})?$");
    return std::regex_match(text, colorRegex);
}

bool IsAttachmentsStrictMode()
{
    const char *value = std::getenv("JPWABC_ATTACHMENTS_STRICT");
    if (value == nullptr) {
        return false;
    }
    std::string normalized(value);
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
        [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return normalized == "1" || normalized == "true" || normalized == "yes" || normalized == "on";
}

void AppendUtf8Codepoint(std::string &target, unsigned int codepoint)
{
    if (codepoint <= 0x7F) {
        target.push_back(static_cast<char>(codepoint));
        return;
    }
    if (codepoint <= 0x7FF) {
        target.push_back(static_cast<char>(0xC0 | ((codepoint >> 6) & 0x1F)));
        target.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        return;
    }
    if (codepoint <= 0xFFFF) {
        target.push_back(static_cast<char>(0xE0 | ((codepoint >> 12) & 0x0F)));
        target.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
        target.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
        return;
    }
    if (codepoint <= 0x10FFFF) {
        target.push_back(static_cast<char>(0xF0 | ((codepoint >> 18) & 0x07)));
        target.push_back(static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F)));
        target.push_back(static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F)));
        target.push_back(static_cast<char>(0x80 | (codepoint & 0x3F)));
    }
}

std::string DecodeAttachmentUnicodeToken(const std::string &token)
{
    if (!IsAttachmentUnicodeToken(token)) {
        return token;
    }
    const std::string payload = TrimCopy(token.substr(1, token.size() - 2));
    std::string decoded;
    for (size_t i = 0; i < payload.size();) {
        if ((i + 2) <= payload.size() && payload.compare(i, 2, "\\n") == 0) {
            decoded.push_back('\n');
            i += 2;
            continue;
        }
        if ((i + 6) <= payload.size() && payload.compare(i, 2, "\\x") == 0) {
            unsigned int codepoint = 0;
            std::istringstream hexIn(payload.substr(i + 2, 4));
            hexIn >> std::hex >> codepoint;
            if (hexIn.fail()) {
                return token;
            }
            AppendUtf8Codepoint(decoded, codepoint);
            i += 6;
            continue;
        }
        return token;
    }
    return decoded.empty() ? token : decoded;
}

struct AttachmentRenderTarget {
    std::string m_dirText;
};

/**
 * @brief Parse ims payload in Text attachment value.
 * @param token Text payload token, e.g. "{ims:0,23.9,4}".
 * @param mode Parsed mode field.
 * @param width Parsed width field.
 * @param repeatCount Parsed repeat-count field.
 * @return true if token is a valid ims payload.
 */
bool ParseImsTextPayload(const std::string &token, int &mode, double &width, int &repeatCount)
{
    std::string normalized = TrimCopy(token);
    if (normalized.size() < 7 || normalized.front() != '{' || normalized.back() != '}') {
        return false;
    }
    normalized = TrimCopy(normalized.substr(1, normalized.size() - 2));
    if (normalized.rfind("ims:", 0) != 0) {
        return false;
    }
    const std::string payload = TrimCopy(normalized.substr(4));
    const std::vector<std::string> fields = SplitCsvValues(payload);
    if (fields.size() != 3) {
        return false;
    }
    int parsedMode = 0;
    int parsedRepeat = 0;
    double parsedWidth = 0.0;
    if (!ParseIntStrict(fields.at(0), parsedMode) || !ParseDoubleStrict(fields.at(1), parsedWidth)
        || !ParseIntStrict(fields.at(2), parsedRepeat)) {
        return false;
    }
    mode = parsedMode;
    width = parsedWidth;
    repeatCount = parsedRepeat;
    return true;
}

bool ValidateAttachmentsValues(const std::string &type, const std::vector<std::string> &values, int lineNo)
{
    const bool strictMode = IsAttachmentsStrictMode();
    auto parseBoolField = [&](size_t index) -> bool {
        bool parsed = false;
        return ParseBoolStrict(values.at(index), parsed);
    };
    auto parseDoublePositive = [&](size_t index) -> bool {
        double parsed = 0.0;
        return ParseDoubleStrict(values.at(index), parsed) && parsed > 0.0;
    };
    auto parseDoubleNonNegative = [&](size_t index) -> bool {
        double parsed = 0.0;
        return ParseDoubleStrict(values.at(index), parsed) && parsed >= 0.0;
    };
    auto parseIntInRange = [&](size_t index, int minValue, int maxValue) -> bool {
        int parsed = 0;
        return ParseIntStrict(values.at(index), parsed) && parsed >= minValue && parsed <= maxValue;
    };

    if (type == "Text") {
        const size_t maxCount = strictMode ? 4 : 8;
        if (values.size() < 2 || values.size() > maxCount) {
            return false;
        }
        if (values.at(0).empty() || values.at(1).empty()) {
            return false;
        }
        size_t cursor = 2;
        if (cursor < values.size() && IsAttachmentBracedToken(values.at(cursor), true)) {
            ++cursor;
        }
        if (cursor < values.size() && IsAttachmentOccupyToken(values.at(cursor))) {
            ++cursor;
        }
        if (cursor < values.size() && IsAttachmentColorToken(values.at(cursor))) {
            ++cursor;
        }
        if (cursor < values.size() && parseBoolField(cursor)) {
            ++cursor;
        }
        if (cursor < values.size() && parseBoolField(cursor)) {
            ++cursor;
        }
        if (cursor < values.size() && !values.at(cursor).empty()) {
            ++cursor;
        }
        if (cursor != values.size()) {
            return false;
        }
        return true;
    }
    if (type == "FangZi") {
        static const std::unordered_set<std::string> styles
            = { "Full", "Left", "Right", "RepeatNoCount", "DashedLine", "Line", "WaveLine" };
        if (values.size() != 4) {
            return false;
        }
        if (!styles.contains(values.at(0)) || !parseDoublePositive(1) || values.at(2).empty() || !parseBoolField(3)) {
            return false;
        }
        return true;
    }
    if (type == "Arc") {
        static const std::unordered_set<std::string> styles = { "Full", "Left", "Right" };
        if (values.size() != 6) {
            return false;
        }
        if (!styles.contains(values.at(0)) || !parseIntInRange(1, 0, 3) || !parseDoubleNonNegative(2)
            || !parseDoubleNonNegative(3) || !parseIntInRange(4, 0, 20) || !parseBoolField(5)) {
            return false;
        }
        return true;
    }
    if (type == "Dynamic") {
        // Dynamic 当前导出阶段忽略；解析阶段做宽松接收，避免历史数据阻断导入。
        if (values.empty()) {
            return false;
        }
        if (values.size() == 4 && parseDoublePositive(0) && parseBoolField(1) && parseBoolField(2) && parseBoolField(3)) {
            return true;
        }
        LogWarning("JPWABC import: Dynamic payload is non-canonical at line %d, accepted and ignored in export", lineNo);
        return true;
    }
    if (type == "Often") {
        const size_t maxCount = strictMode ? 3 : 5;
        if (values.empty() || values.size() > maxCount) {
            return false;
        }
        if (values.at(0).empty()) {
            return false;
        }
        size_t cursor = 1;
        if (cursor < values.size() && IsAttachmentBracedToken(values.at(cursor), true)) {
            ++cursor;
        }
        if (cursor < values.size() && IsAttachmentOccupyToken(values.at(cursor))) {
            ++cursor;
        }
        if (cursor < values.size() && IsAttachmentColorToken(values.at(cursor))) {
            ++cursor;
        }
        if (cursor < values.size() && parseBoolField(cursor)) {
            ++cursor;
        }
        if (cursor != values.size()) {
            return false;
        }
        return true;
    }
    if (type == "Extend") {
        const size_t maxCount = strictMode ? 3 : 5;
        if (values.empty() || values.size() > maxCount) {
            return false;
        }
        if (!IsAttachmentUnicodeToken(values.at(0))) {
            return false;
        }
        size_t cursor = 1;
        if (cursor < values.size() && IsAttachmentBracedToken(values.at(cursor), true)) {
            ++cursor;
        }
        if (cursor < values.size() && IsAttachmentOccupyToken(values.at(cursor))) {
            ++cursor;
        }
        if (cursor < values.size() && IsAttachmentColorToken(values.at(cursor))) {
            ++cursor;
        }
        if (cursor < values.size() && parseBoolField(cursor)) {
            ++cursor;
        }
        if (cursor != values.size()) {
            return false;
        }
        return true;
    }
    if (type == "Branch") {
        if (values.size() < 5 || values.size() > 10) {
            return false;
        }
        if (!parseBoolField(0) || !parseIntInRange(1, 1, std::numeric_limits<int>::max())
            || !parseIntInRange(2, 1, std::numeric_limits<int>::max())
            || !parseIntInRange(3, 1, std::numeric_limits<int>::max()) || !IsAttachmentBracedToken(values.at(4), false)) {
            return false;
        }
        if (values.size() >= 6 && !IsAttachmentBracedToken(values.at(5), true)) {
            return false;
        }
        if (values.size() >= 7 && !IsAttachmentBracedToken(values.at(6), true)) {
            return false;
        }
        if (values.size() >= 8 && !IsAttachmentOccupyToken(values.at(7))) {
            return false;
        }
        if (values.size() >= 9 && !parseBoolField(8)) {
            return false;
        }
        if (values.size() >= 10 && values.at(9).empty()) {
            return false;
        }
        return true;
    }
    if (type == "Brace") {
        static const std::unordered_set<std::string> braceTypes = { "ZhiKuoHao", "HuaKuoHao" };
        static const std::unordered_set<std::string> directions = { "Left", "Right" };
        if (values.size() < 4 || values.size() > 5) {
            return false;
        }
        if (!braceTypes.contains(values.at(0)) || !directions.contains(values.at(1)) || !parseDoublePositive(2)
            || !IsAttachmentOccupyToken(values.at(3))) {
            return false;
        }
        if (values.size() == 5 && !parseDoubleNonNegative(4)) {
            return false;
        }
        return true;
    }

    if (strictMode) {
        LogError("JPWABC import: unknown Attachments type '%s' at line %d under strict mode", type.c_str(), lineNo);
        return false;
    }
    LogWarning("JPWABC import: unknown Attachments type '%s' at line %d, fallback to generic parsing", type.c_str(), lineNo);
    return !values.empty();
}

bool SplitWordsLyricUnits(const std::string &line, std::vector<std::string> &units)
{
    units.clear();
    const std::u32string text = UTF8to32(line);
    auto isWordsPunctuation = [](char32_t ch) {
        switch (ch) {
            case U'，':
            case U'。':
            case U'！':
            case U'？':
            case U'；':
            case U'：':
            case U'、':
            case U',':
            case U'.':
            case U'!':
            case U'?':
            case U';':
            case U':':
                return true;
            default:
                return false;
        }
    };
    bool inQuotedBlock = false;
    char32_t quoteEnd = U'"';
    auto appendUnitsFromBracePayload = [&](const std::u32string &payload) {
        const std::string payloadUtf8 = UTF32to8(payload);
        static const std::regex prefixRegex("^\\(([^\\)]*)\\)\\[([^\\]]+)\\]$");
        std::smatch prefixMatch;
        if (std::regex_match(payloadUtf8, prefixMatch, prefixRegex)) {
            if (!prefixMatch.str(1).empty()) {
                units.push_back("(" + prefixMatch.str(1) + ")" + prefixMatch.str(2));
            }
            else {
                units.push_back(prefixMatch.str(2));
            }
            return;
        }
        if (payload.find(U'_') != std::u32string::npos) {
            for (const char32_t cp : payload) {
                if (cp == U'_') {
                    units.push_back("/");
                    continue;
                }
                if ((cp == U' ') || (cp == U'\t') || (cp == U'\r') || (cp == U'\n')) {
                    continue;
                }
                units.push_back(UTF32to8(std::u32string(1, cp)));
            }
            return;
        }
        units.push_back(payloadUtf8);
    };

    for (size_t i = 0; i < text.size(); ++i) {
        const char32_t ch = text.at(i);
        if ((ch == U' ') || (ch == U'\t') || (ch == U'\r') || (ch == U'\n')) {
            continue;
        }
        if (inQuotedBlock) {
            units.push_back(UTF32to8(std::u32string(1, ch)));
            if (ch == quoteEnd) {
                inQuotedBlock = false;
            }
            continue;
        }
        if (ch == U'"' || ch == U'"') {
            inQuotedBlock = true;
            quoteEnd = (ch == U'"') ? U'"' : U'"';
            units.push_back(UTF32to8(std::u32string(1, ch)));
            continue;
        }
        if (ch == U'/') {
            units.push_back("/");
            continue;
        }
        if (ch == U'{') {
            size_t closeIndex = i + 1;
            while (closeIndex < text.size() && text.at(closeIndex) != U'}') {
                ++closeIndex;
            }
            if (closeIndex >= text.size()) {
                return false;
            }
            appendUnitsFromBracePayload(text.substr(i + 1, closeIndex - i - 1));
            i = closeIndex;
            continue;
        }
        if (ch == U'(') {
            size_t closeIndex = i + 1;
            while (closeIndex < text.size() && text.at(closeIndex) != U')') {
                ++closeIndex;
            }
            if (closeIndex < text.size()) {
                const std::u32string payload = text.substr(i + 1, closeIndex - i - 1);
                const size_t bracketLeft = payload.find(U'[');
                const size_t bracketRight = payload.find(U']');
                if (bracketLeft != std::u32string::npos && bracketRight != std::u32string::npos
                    && bracketLeft < bracketRight) {
                    units.push_back(UTF32to8(payload.substr(bracketLeft + 1, bracketRight - bracketLeft - 1)));
                    i = closeIndex;
                    continue;
                }
            }
        }
        if ((i + 1) < text.size()) {
            const char32_t next = text.at(i + 1);
            if (isWordsPunctuation(next)) {
                std::u32string merged;
                merged.push_back(ch);
                merged.push_back(next);
                units.push_back(UTF32to8(merged));
                ++i;
                continue;
            }
        }
        units.push_back(UTF32to8(std::u32string(1, ch)));
    }
    if (inQuotedBlock) {
        return false;
    }
    return true;
}

bool IsWordsSkipSymbol(const std::string &unit)
{
    return unit == "/";
}

bool ParseBalancedToken(
    const std::string &line, size_t start, char openChar, char closeChar, size_t &endExclusive)
{
    if (start >= line.size() || line.at(start) != openChar) {
        return false;
    }
    int depth = 0;
    for (size_t i = start; i < line.size(); ++i) {
        const char ch = line.at(i);
        if (ch == openChar) {
            ++depth;
        }
        else if (ch == closeChar) {
            --depth;
            if (depth == 0) {
                endExclusive = i + 1;
                return true;
            }
        }
    }
    return false;
}

bool IsVoiceNoteSymbol(const std::string &text)
{
    static const std::regex noteRegex(".*([1-7xX]).*");
    return std::regex_match(text, noteRegex);
}

bool IsVoiceRestSymbol(const std::string &text)
{
    static const std::regex restRegex(".*([0zZ-]).*");
    return std::regex_match(text, restRegex);
}

bool TryConsumeVoiceBarlineToken(
    const std::string &line, size_t pos, std::string &kind, std::string &text, size_t &consumed)
{
    struct BarlinePattern {
        const char *m_text;
        const char *m_kind;
    };
    static const std::array<BarlinePattern, 9> patterns = { { { ":|:", "repeat_both" }, { "||/", "barline" },
        { "||", "barline" }, { "|]", "barline" }, { "|/", "barline" }, { "|*", "barline" }, { "|:", "repeat_start" },
        { ":|", "repeat_end" }, { "|", "barline" } } };

    for (const auto &pattern : patterns) {
        const std::string_view token(pattern.m_text);
        if ((pos + token.size() <= line.size()) && (line.compare(pos, token.size(), token) == 0)) {
            kind = pattern.m_kind;
            text = std::string(token);
            consumed = token.size();
            return true;
        }
    }
    return false;
}

bool ParseVoiceTimingControl(const std::string &text, double &duration)
{
    static const std::regex timingRegex("^\\{C:([-+]?[0-9]*\\.?[0-9]+)(?:\\s*,\\s*[^}]+)?\\}$");
    std::smatch match;
    if (!std::regex_match(text, match, timingRegex)) {
        return false;
    }
    return ParseDoubleStrict(match.str(1), duration);
}

bool ParseExpressionTempo(const std::string &text, double &tempoMm, data_DURATION &mmUnit)
{
    std::string payload = TrimCopy(text);
    if (payload.empty()) {
        return false;
    }
    if (payload.size() >= 2 && payload.front() == '{' && payload.back() == '}') {
        payload = TrimCopy(payload.substr(1, payload.size() - 2));
    }
    if (payload.empty()) {
        return false;
    }
    const std::vector<std::string> properties = SplitTopLevelCsv(payload);
    if (properties.empty()) {
        return false;
    }
    static const std::regex propertyRegex("^([A-Za-z])\\s*=\\s*([-+]?[0-9]*\\.?[0-9]+)");
    std::smatch match;
    if (!std::regex_search(properties.front(), match, propertyRegex)) {
        return false;
    }
    double parsedMm = 0.0;
    if (!ParseDoubleStrict(match.str(2), parsedMm) || parsedMm <= 0.0) {
        return false;
    }
    tempoMm = parsedMm;
    const char unitCode = static_cast<char>(std::toupper(static_cast<unsigned char>(match.str(1).front())));
    switch (unitCode) {
        case 'W': mmUnit = DURATION_1; break;
        case 'H': mmUnit = DURATION_2; break;
        case 'J': mmUnit = DURATION_4; break;
        case 'E': mmUnit = DURATION_8; break;
        case 'S': mmUnit = DURATION_16; break;
        case 'T': mmUnit = DURATION_32; break;
        default: mmUnit = DURATION_4; break;
    }
    return true;
}

bool ParseKeyNameToFifths(const std::string &rawKey, int &fifths)
{
    std::string key = TrimCopy(rawKey);
    if (key.empty()) {
        return false;
    }
    std::transform(key.begin(), key.end(), key.begin(), [](unsigned char ch) { return static_cast<char>(std::toupper(ch)); });
    static const std::unordered_map<std::string, int> majorFifths = {
        { "CB", -7 }, { "GB", -6 }, { "DB", -5 }, { "AB", -4 }, { "EB", -3 }, { "BB", -2 }, { "F", -1 },
        { "C", 0 },   { "G", 1 },   { "D", 2 },   { "A", 3 },   { "E", 4 },   { "B", 5 },   { "F#", 6 }, { "C#", 7 }
    };
    const auto iter = majorFifths.find(key);
    if (iter == majorFifths.end()) {
        return false;
    }
    fifths = iter->second;
    return true;
}

bool ParseKeyAndMetersTitle(const std::string &text, int &keyFifths, int &meterCount, int &meterUnit)
{
    std::string payload = TrimCopy(text);
    if (payload.empty()) {
        return false;
    }
    if (payload.size() >= 2 && payload.front() == '{' && payload.back() == '}') {
        payload = TrimCopy(payload.substr(1, payload.size() - 2));
    }
    const std::vector<std::string> fields = SplitTopLevelCsv(payload);
    if (fields.empty()) {
        return false;
    }

    bool hasKey = false;
    bool hasMeter = false;
    static const std::regex keyRegex("^1\\s*=\\s*([#bB]?[A-Ga-g])$");
    static const std::regex meterRegex("^([0-9]+)\\s*/\\s*([0-9]+)$");
    for (const std::string &fieldRaw : fields) {
        const std::string field = TrimCopy(fieldRaw);
        std::smatch match;
        if (!hasKey && std::regex_match(field, match, keyRegex)) {
            hasKey = ParseKeyNameToFifths(match.str(1), keyFifths);
            continue;
        }
        if (!hasMeter && std::regex_match(field, match, meterRegex)) {
            int count = 0;
            int unit = 0;
            if (ParseIntStrict(match.str(1), count) && ParseIntStrict(match.str(2), unit) && count > 0 && unit > 0) {
                meterCount = count;
                meterUnit = unit;
                hasMeter = true;
            }
        }
    }
    return hasKey || hasMeter;
}

bool ExtractKeyNameFromKeyAndMetersTitle(const std::string &text, std::string &keyName)
{
    std::string payload = TrimCopy(text);
    if (payload.empty()) {
        return false;
    }
    if (payload.size() >= 2 && payload.front() == '{' && payload.back() == '}') {
        payload = TrimCopy(payload.substr(1, payload.size() - 2));
    }
    const std::vector<std::string> fields = SplitTopLevelCsv(payload);
    static const std::regex keyRegex("1\\s*=\\s*([A-Ga-g])\\s*([#bB]?)");
    static const std::regex legacyKeyRegex("1\\s*=\\s*([#bB])\\s*([A-Ga-g])");
    for (const std::string &fieldRaw : fields) {
        const std::string field = TrimCopy(fieldRaw);
        std::smatch match;
        if (std::regex_match(field, match, keyRegex)) {
            std::string normalized;
            normalized.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(match.str(1).front()))));
            if (match.size() >= 3 && !match.str(2).empty()) {
                const char acc = match.str(2).front();
                normalized.push_back((acc == 'B') ? 'b' : acc);
            }
            keyName = normalized;
            return true;
        }
        if (std::regex_match(field, match, legacyKeyRegex)) {
            std::string normalized;
            normalized.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(match.str(2).front()))));
            const char acc = match.str(1).front();
            normalized.push_back((acc == 'B') ? 'b' : acc);
            keyName = normalized;
            return true;
        }
    }
    return false;
}

bool ParseVoiceTupletStart(const std::string &text, int &groupSize)
{
    static const std::regex tupletRegex("^\\{\\(([0-9]+)\\}$");
    std::smatch match;
    if (!std::regex_match(text, match, tupletRegex)) {
        return false;
    }
    if (!ParseIntStrict(match.str(1), groupSize)) {
        return false;
    }
    return (groupSize > 1);
}

bool ParseVoiceOverlayType(const std::string &text, std::string &overlayType)
{
    static const std::regex overlayRegex("^\\{\\s*(jz|deb|dsb)\\b[^\\}]*\\}$", std::regex_constants::icase);
    std::smatch match;
    if (!std::regex_match(text, match, overlayRegex)) {
        return false;
    }
    overlayType = match.str(1);
    std::transform(overlayType.begin(), overlayType.end(), overlayType.begin(), [](unsigned char ch) {
        return static_cast<char>(std::tolower(ch));
    });
    return true;
}

bool ParseVoiceGraceMarker(const std::string &text, bool &isAfterGrace)
{
    if (text.size() > 64) {
        return false;
    }
    if (text.find('+') != std::string::npos || text.find('|') != std::string::npos
        || text.find(':') != std::string::npos) {
        return false;
    }
    static const std::regex graceRegex("^\\[\\s*([hH])?[^\\]]*\\]$");
    std::smatch match;
    if (!std::regex_match(text, match, graceRegex)) {
        return false;
    }
    isAfterGrace = match[1].matched;
    return true;
}

bool ParseVoiceChordBracketToken(const std::string &text)
{
    static const std::regex chordRegex("^\\[\\s*[#b0-7zZgGdD',\\s]+\\s*\\]$");
    if (!std::regex_match(text, chordRegex)) {
        return false;
    }
    for (const char ch : text) {
        if (ch >= '1' && ch <= '7') {
            return true;
        }
    }
    return false;
}

bool ParseVoiceBraceGraceMarker(const std::string &text, std::string &payload)
{
    int tupletGroupSize = 0;
    if (ParseVoiceTupletStart(text, tupletGroupSize)) {
        return false;
    }
    std::string overlayType;
    if (ParseVoiceOverlayType(text, overlayType)) {
        return false;
    }
    static const std::regex wrappedRegex("^\\{\\s*([^{}]+?)\\s*\\}$");
    std::smatch match;
    if (!std::regex_match(text, match, wrappedRegex)) {
        return false;
    }
    const std::string inner = TrimCopy(match.str(1));
    if (inner.empty() || inner.rfind("C:", 0) == 0) {
        return false;
    }
    bool hasPitch = false;
    for (const char raw : inner) {
        const unsigned char ch = static_cast<unsigned char>(raw);
        if ((raw >= '1' && raw <= '7')) {
            hasPitch = true;
            continue;
        }
        if ((raw == '#') || (raw == 'b') || (raw == '\'') || (raw == ',') || (raw == 'g') || (raw == 'G')
            || (raw == 'd') || (raw == 'D') || (raw == '0') || std::isspace(ch)) {
            continue;
        }
        return false;
    }
    if (!hasPitch) {
        return false;
    }
    payload = inner;
    return true;
}

bool ParseVoiceLineBreakDirective(const std::string &text)
{
    static const std::regex lineBreakDirectiveRegex("^\\$\\(\\s*(?:[Tt]rue|[Ff]alse)(?:\\s*,\\s*[^)]*)?\\s*\\)$");
    return std::regex_match(text, lineBreakDirectiveRegex);
}

bool ParseVoiceMeterDirective(const std::string &text, int &meterCount, int &meterUnit)
{
    static const std::regex meterDirectiveRegex("^\\s*([0-9]+)\\s*/\\s*([0-9]+)\\s*$");
    std::smatch match;
    if (!std::regex_match(text, match, meterDirectiveRegex)) {
        return false;
    }
    int count = 0;
    int unit = 0;
    if (!ParseIntStrict(match.str(1), count) || !ParseIntStrict(match.str(2), unit)) {
        return false;
    }
    if (count <= 0 || unit <= 0) {
        return false;
    }
    meterCount = count;
    meterUnit = unit;
    return true;
}

bool IsUnsupportedFreeMeterToken(const std::string &text)
{
    static const std::regex freeMeterRegex("^\\s*0\\s*/\\s*([1-9][0-9]*)\\s*$");
    return std::regex_match(text, freeMeterRegex);
}

bool ContainsUnsupportedFreeMeterInKeyAndMeters(const std::string &text)
{
    std::string payload = TrimCopy(text);
    if (payload.empty()) {
        return false;
    }
    if (payload.size() >= 2 && payload.front() == '{' && payload.back() == '}') {
        payload = TrimCopy(payload.substr(1, payload.size() - 2));
    }
    const std::vector<std::string> fields = SplitTopLevelCsv(payload);
    for (const std::string &fieldRaw : fields) {
        if (IsUnsupportedFreeMeterToken(TrimCopy(fieldRaw))) {
            return true;
        }
    }
    return false;
}

struct VoiceRenderableAtom {
    bool m_isRest = false;
    bool m_isCrossHeadNote = false;
    int m_scaleDegree = 1;
    int m_octaveShift = 0;
    int m_accidental = 0;
    bool m_hasExplicitAccidental = false;
    bool m_tieStart = false;
    bool m_tieEnd = false;
    int m_chordGroupId = 0;
    int m_tupletStartGroupSize = 0;
    bool m_tupletEnd = false;
    bool m_parenStart = false;
    bool m_parenEnd = false;
    std::string m_durationMarkers; // 绑定到当前 atom 的局部时值标记（如 "_.", "__", "--", "/"）
};

data_PITCHNAME PitchNameFromScaleDegree(int scaleDegree)
{
    static const std::array<data_PITCHNAME, 7> degreeToPitch
        = { PITCHNAME_c, PITCHNAME_d, PITCHNAME_e, PITCHNAME_f, PITCHNAME_g, PITCHNAME_a, PITCHNAME_b };
    const int normalized = ((scaleDegree - 1) % 7 + 7) % 7;
    return degreeToPitch.at(static_cast<size_t>(normalized));
}

data_PITCHNAME PitchNameFromChar(char ch)
{
    switch (ch) {
        case 'c':
        case 'C': return PITCHNAME_c;
        case 'd':
        case 'D': return PITCHNAME_d;
        case 'e':
        case 'E': return PITCHNAME_e;
        case 'f':
        case 'F': return PITCHNAME_f;
        case 'g':
        case 'G': return PITCHNAME_g;
        case 'a':
        case 'A': return PITCHNAME_a;
        case 'b':
        case 'B': return PITCHNAME_b;
        default: return PITCHNAME_c;
    }
}

int KeyAlterForPname(data_PITCHNAME pname, int keyFifths)
{
    static const std::array<data_PITCHNAME, 7> sharpOrder
        = { PITCHNAME_f, PITCHNAME_c, PITCHNAME_g, PITCHNAME_d, PITCHNAME_a, PITCHNAME_e, PITCHNAME_b };
    static const std::array<data_PITCHNAME, 7> flatOrder
        = { PITCHNAME_b, PITCHNAME_e, PITCHNAME_a, PITCHNAME_d, PITCHNAME_g, PITCHNAME_c, PITCHNAME_f };
    if (keyFifths > 0) {
        const int count = std::min(keyFifths, 7);
        for (int i = 0; i < count; ++i) {
            if (sharpOrder.at(static_cast<size_t>(i)) == pname) {
                return 1;
            }
        }
    }
    if (keyFifths < 0) {
        const int count = std::min(-keyFifths, 7);
        for (int i = 0; i < count; ++i) {
            if (flatOrder.at(static_cast<size_t>(i)) == pname) {
                return -1;
            }
        }
    }
    return 0;
}

bool AccidentalFromAlter(int alter, data_ACCIDENTAL_WRITTEN &accid)
{
    switch (alter) {
        case -2: accid = ACCIDENTAL_WRITTEN_ff; return true;
        case -1: accid = ACCIDENTAL_WRITTEN_f; return true;
        case 0: accid = ACCIDENTAL_WRITTEN_n; return true;
        case 1: accid = ACCIDENTAL_WRITTEN_s; return true;
        case 2: accid = ACCIDENTAL_WRITTEN_ss; return true;
        default: return false;
    }
}


struct QuantizedDuration {
    data_DURATION m_dur = DURATION_4;
    int m_dots = 0;
    double m_quarter = 1.0;
};

QuantizedDuration QuantizeQuarterDurationPolicy(double quarter, int maxDots = 2)
{
    static const std::array<std::pair<data_DURATION, double>, 6> base = { { { DURATION_1, 4.0 }, { DURATION_2, 2.0 },
        { DURATION_4, 1.0 }, { DURATION_8, 0.5 }, { DURATION_16, 0.25 }, { DURATION_32, 0.125 } } };
    static const std::array<double, 3> dotFactor = { 1.0, 1.5, 1.75 };
    const int clampedMaxDots = std::clamp(maxDots, 0, 2);
    double q = std::max(0.0, quarter);
    QuantizedDuration best;
    double bestDiff = std::numeric_limits<double>::infinity();
    for (const auto &b : base) {
        for (int dots = 0; dots <= clampedMaxDots; ++dots) {
            const double qCand = b.second * dotFactor.at(static_cast<size_t>(dots));
            const double diff = std::fabs(q - qCand);
            if (diff + 1e-9 < bestDiff) {
                bestDiff = diff;
                best.m_dur = b.first;
                best.m_dots = dots;
                best.m_quarter = qCand;
            }
        }
    }
    return best;
}

std::string RemoveBalancedControlBlocks(const std::string &text)
{
    std::string stripped;
    stripped.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text.at(i) == '{') {
            size_t end = i;
            if (ParseBalancedToken(text, i, '{', '}', end)) {
                i = end - 1;
                continue;
            }
        }
        stripped.push_back(text.at(i));
    }
    return stripped;
}

bool IsPlainRestLikeSymbolStripped(const std::string &stripped)
{
    bool hasRestCore = false;
    for (char ch : stripped) {
        if (ch == '0' || ch == 'z' || ch == 'Z') {
            hasRestCore = true;
            continue;
        }
        if (ch >= '1' && ch <= '7') {
            return false;
        }
    }
    return hasRestCore;
}

bool IsPlainRestLikeSymbol(const std::string &text)
{
    return IsPlainRestLikeSymbolStripped(RemoveBalancedControlBlocks(text));
}

double ParseVoiceSymbolBeatUnitStripped(const std::string &stripped)
{
    const size_t slashCount = static_cast<size_t>(std::count(stripped.begin(), stripped.end(), '/'));
    double baseDuration = 1.0;
    for (size_t i = 0; i < slashCount; ++i) {
        baseDuration *= 0.5;
    }
    const int dotCount = static_cast<int>(std::count(stripped.begin(), stripped.end(), '.'));
    if (dotCount == 1) {
        baseDuration *= 1.5;
    }
    else if (dotCount >= 2) {
        baseDuration *= 1.75;
    }
    return baseDuration;
}

double ParseVoiceSymbolBeatUnit(const std::string &text)
{
    return ParseVoiceSymbolBeatUnitStripped(RemoveBalancedControlBlocks(text));
}

bool ParseVoiceExplicitDurationFromMarkersStripped(
    const std::string &stripped, data_DURATION &duration, int &dots, double &quarter)
{
    const int dashCount = static_cast<int>(std::count(stripped.begin(), stripped.end(), '-'));
    const int underscoreCount = static_cast<int>(std::count(stripped.begin(), stripped.end(), '_'));
    const int dotCount = std::clamp(static_cast<int>(std::count(stripped.begin(), stripped.end(), '.')), 0, 2);
    dots = 0;
    auto applyDots = [&](double baseQuarter) {
        dots = dotCount;
        if (dotCount == 1) {
            return baseQuarter * 1.5;
        }
        if (dotCount >= 2) {
            return baseQuarter * 1.75;
        }
        return baseQuarter;
    };
    if (underscoreCount >= 2) {
        duration = DURATION_16;
        quarter = applyDots(0.25);
        return true;
    }
    if (underscoreCount == 1) {
        duration = DURATION_8;
        quarter = applyDots(0.5);
        return true;
    }
    if (dashCount >= 3) {
        duration = DURATION_1;
        quarter = 4.0;
        return true;
    }
    if (dashCount == 2) {
        duration = DURATION_2;
        dots = 1;
        quarter = 3.0;
        return true;
    }
    if (dashCount == 1) {
        duration = DURATION_2;
        quarter = 2.0;
        return true;
    }
    return false;
}

std::string RemoveVoiceTimingControlBlocks(const std::string &rawLine)
{
    static const std::regex timingControlRegex("\\{C:([^}]+)\\}");
    return std::regex_replace(rawLine, timingControlRegex, "");
}

// 从 Voice 原子 token 中抽取可渲染单元（音符/休止/升降号/八度偏移/连音起止）。
std::vector<VoiceRenderableAtom> ParseVoiceRenderableAtoms(const std::string &text)
{
    std::vector<VoiceRenderableAtom> atoms;
    int pendingAccidental = 0;
    bool pendingAccidentalExplicit = false;
    bool pendingTupletEnd = false;
    int pendingTupletStartGroupSize = 0;
    int activeTupletGroupSize = 0;
    bool pendingParenStart = false;
    bool inChordBracket = false;
    int chordGroupCounter = 0;
    int currentChordGroupId = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        const char ch = text.at(i);
        if (ch == '[') {
            inChordBracket = true;
            currentChordGroupId = ++chordGroupCounter;
            continue;
        }
        if (ch == ']') {
            inChordBracket = false;
            currentChordGroupId = 0;
            continue;
        }
        if (ch == '{') {
            size_t end = i;
            if (ParseBalancedToken(text, i, '{', '}', end)) {
                const std::string block = text.substr(i, end - i);
                int groupSize = 0;
                if (ParseVoiceTupletStart(block, groupSize)) {
                    pendingTupletStartGroupSize = groupSize;
                    i = end - 1;
                    continue;
                }
                const std::string payload = TrimCopy(block.substr(1, block.size() - 2));
                if (payload.rfind("(,", 0) == 0) {
                    pendingParenStart = true;
                    i = end - 1;
                    continue;
                }
            }
        }
        if (ch == '(') {
            pendingParenStart = true;
            continue;
        }
        if (ch == ')') {
            if (activeTupletGroupSize > 0) {
                if (!atoms.empty()) {
                    atoms.back().m_tupletEnd = true;
                }
                else {
                    pendingTupletEnd = true;
                }
                activeTupletGroupSize = 0;
                continue;
            }
            if (!atoms.empty()) {
                atoms.back().m_parenEnd = true;
            }
            continue;
        }
        if (ch == '#') {
            if (pendingAccidentalExplicit && pendingAccidental == -1) {
                pendingAccidental = 0;
            }
            else {
                pendingAccidental = 1;
            }
            pendingAccidentalExplicit = true;
            continue;
        }
        if (ch == 'b') {
            if (pendingAccidentalExplicit && pendingAccidental == 1) {
                pendingAccidental = 0;
            }
            else {
                pendingAccidental = -1;
            }
            pendingAccidentalExplicit = true;
            continue;
        }
        if (ch >= '1' && ch <= '7') {
            VoiceRenderableAtom atom;
            atom.m_isRest = false;
            atom.m_chordGroupId = inChordBracket ? currentChordGroupId : 0;
            atom.m_scaleDegree = ch - '0';
            atom.m_accidental = pendingAccidental;
            atom.m_hasExplicitAccidental = pendingAccidentalExplicit;
            pendingAccidental = 0;
            pendingAccidentalExplicit = false;
            atom.m_tieStart = false;
            if (pendingTupletStartGroupSize > 0) {
                atom.m_tupletStartGroupSize = pendingTupletStartGroupSize;
                activeTupletGroupSize = pendingTupletStartGroupSize;
                pendingTupletStartGroupSize = 0;
            }
            if (pendingTupletEnd) {
                atom.m_tupletEnd = true;
                pendingTupletEnd = false;
                activeTupletGroupSize = 0;
            }
            if (pendingParenStart) {
                atom.m_parenStart = true;
                pendingParenStart = false;
            }
            while ((i + 1) < text.size()) {
                const char marker = text.at(i + 1);
                if (marker == '\'') {
                    ++atom.m_octaveShift;
                    ++i;
                }
                else if (marker == ',') {
                    --atom.m_octaveShift;
                    ++i;
                }
                else if (marker == 'g' || marker == 'G') {
                    ++atom.m_octaveShift;
                    ++i;
                }
                else if (marker == 'd' || marker == 'D') {
                    --atom.m_octaveShift;
                    ++i;
                }
                else if (marker == ')') {
                    if (activeTupletGroupSize > 0) {
                        atom.m_tupletEnd = true;
                        activeTupletGroupSize = 0;
                    }
                    else {
                        atom.m_parenEnd = true;
                    }
                    ++i;
                }
                else if (marker == '_' || marker == '.' || marker == '-' || marker == '/') {
                    atom.m_durationMarkers.push_back(marker);
                    ++i;
                }
                else {
                    break;
                }
            }
            atoms.push_back(atom);
            continue;
        }
        if (ch == 'x' || ch == 'X') {
            VoiceRenderableAtom atom;
            atom.m_isRest = false;
            atom.m_isCrossHeadNote = true;
            atom.m_chordGroupId = inChordBracket ? currentChordGroupId : 0;
            atom.m_scaleDegree = 1; // X 音头固定导出为 C4（不参与唱名换算）
            if (pendingTupletStartGroupSize > 0) {
                atom.m_tupletStartGroupSize = pendingTupletStartGroupSize;
                activeTupletGroupSize = pendingTupletStartGroupSize;
                pendingTupletStartGroupSize = 0;
            }
            if (pendingTupletEnd) {
                atom.m_tupletEnd = true;
                pendingTupletEnd = false;
                activeTupletGroupSize = 0;
            }
            if (pendingParenStart) {
                atom.m_parenStart = true;
                pendingParenStart = false;
            }
            while ((i + 1) < text.size()) {
                const char marker = text.at(i + 1);
                if (marker == ')') {
                    if (activeTupletGroupSize > 0) {
                        atom.m_tupletEnd = true;
                        activeTupletGroupSize = 0;
                    }
                    else {
                        atom.m_parenEnd = true;
                    }
                    ++i;
                }
                else if (marker == '_' || marker == '.' || marker == '-' || marker == '/') {
                    atom.m_durationMarkers.push_back(marker);
                    ++i;
                }
                else {
                    break;
                }
            }
            atoms.push_back(atom);
            pendingAccidental = 0;
            pendingAccidentalExplicit = false;
            continue;
        }
        if (ch == '0' || ch == 'z' || ch == 'Z') {
            VoiceRenderableAtom atom;
            atom.m_isRest = true;
            atom.m_chordGroupId = inChordBracket ? currentChordGroupId : 0;
            if (pendingTupletStartGroupSize > 0) {
                atom.m_tupletStartGroupSize = pendingTupletStartGroupSize;
                activeTupletGroupSize = pendingTupletStartGroupSize;
                pendingTupletStartGroupSize = 0;
            }
            if (pendingTupletEnd) {
                atom.m_tupletEnd = true;
                pendingTupletEnd = false;
                activeTupletGroupSize = 0;
            }
            atoms.push_back(atom);
            pendingAccidental = 0;
            pendingAccidentalExplicit = false;
            continue;
        }
        if (!std::isspace(static_cast<unsigned char>(ch))) {
            pendingAccidental = 0;
            pendingAccidentalExplicit = false;
        }
    }
    return atoms;
}

struct VoiceTechniquePlacement {
    std::vector<std::vector<std::string>> m_beforeNotes;
    std::vector<std::string> m_trailing;
};

bool IsVoiceTechniqueToken(const std::string &token)
{
    return token == "BoYin" || token == "BoYin-down" || token == "ChanYin" || token == "ZhongYin" || token == "DunYin"
        || token == "BaoChiYin" || token == "RenYiYanChang";
}

std::vector<std::string> ExtractVoiceTechniqueTokens(const std::string &text)
{
    std::vector<std::string> tokens;
    for (size_t i = 0; i < text.size(); ++i) {
        if (text.at(i) != '{') {
            continue;
        }
        size_t end = i;
        if (!ParseBalancedToken(text, i, '{', '}', end)) {
            continue;
        }
        const std::string payload = TrimCopy(text.substr(i + 1, end - i - 2));
        if (IsVoiceTechniqueToken(payload)) {
            tokens.push_back(payload);
        }
        i = end - 1;
    }
    return tokens;
}

VoiceTechniquePlacement BuildVoiceTechniquePlacement(const std::string &text)
{
    VoiceTechniquePlacement placement;
    std::vector<std::string> pending;
    for (size_t i = 0; i < text.size(); ++i) {
        const char ch = text.at(i);
        if (ch == '{') {
            size_t end = i;
            if (ParseBalancedToken(text, i, '{', '}', end)) {
                const std::string payload = TrimCopy(text.substr(i + 1, end - i - 2));
                if (IsVoiceTechniqueToken(payload)) {
                    pending.push_back(payload);
                }
                i = end - 1;
                continue;
            }
        }
        if (ch >= '1' && ch <= '7') {
            placement.m_beforeNotes.push_back(pending);
            pending.clear();
            while ((i + 1) < text.size()) {
                const char marker = text.at(i + 1);
                if (marker == '\'' || marker == ',' || marker == 'g' || marker == 'G' || marker == 'd' || marker == 'D'
                    || marker == ')' || marker == '_' || marker == '.' || marker == '-' || marker == '/') {
                    ++i;
                }
                else {
                    break;
                }
            }
            continue;
        }
    }
    placement.m_trailing = pending;
    return placement;
}

std::string BuildDiagnosticMessage(
    const std::string &code, const std::string &severity, const std::string &message, int lineNo, int column)
{
    std::ostringstream stream;
    stream << "[" << code << "][" << severity << "] " << message;
    if (lineNo > 0) {
        stream << " (line " << lineNo;
        if (column > 0) {
            stream << ", col " << column;
        }
        stream << ")";
    }
    return stream.str();
}

template <typename ParsedDocumentType>
void AddDiagnostic(ParsedDocumentType &parsedDocument, const std::string &code, const std::string &severity,
    const std::string &message, int lineNo, int column)
{
    using DiagnosticRecordType = typename std::remove_reference_t<decltype(parsedDocument.m_diagnostics)>::value_type;
    DiagnosticRecordType record;
    record.m_code = code;
    record.m_severity = severity;
    record.m_message = message;
    record.m_lineNo = lineNo;
    record.m_column = column;
    parsedDocument.m_diagnostics.push_back(record);
}

template <typename ParsedDocumentType>
void LogDiagnosticError(
    ParsedDocumentType &parsedDocument, const std::string &code, const std::string &message, int lineNo = 0, int column = 0)
{
    AddDiagnostic(parsedDocument, code, "error", message, lineNo, column);
    LogError("%s", BuildDiagnosticMessage(code, "error", message, lineNo, column).c_str());
}

template <typename ParsedDocumentType>
void LogDiagnosticWarning(ParsedDocumentType &parsedDocument, const std::string &code, const std::string &message,
    int lineNo = 0, int column = 0)
{
    AddDiagnostic(parsedDocument, code, "warning", message, lineNo, column);
    LogWarning("%s", BuildDiagnosticMessage(code, "warning", message, lineNo, column).c_str());
}

template <typename ParsedDocumentType>
void LogDiagnosticInfo(
    ParsedDocumentType &parsedDocument, const std::string &code, const std::string &message, int lineNo = 0, int column = 0)
{
    AddDiagnostic(parsedDocument, code, "info", message, lineNo, column);
    LogInfo("%s", BuildDiagnosticMessage(code, "info", message, lineNo, column).c_str());
}

// 预留：DurationResolver 的实现将在后续里程碑替换；当前通过内联映射保证产物存在。

}

// 将已解析的 IR（m_parsedDocument）映射为最小可渲染 Verovio Doc 对象树。
//
// 映射顺序：
//   1. 初始化 Doc 框架：Mdiv → Score → Section
//   2. 解析 KeyAndMeters，确定 pitchKeyName / meterCount / beatUnitQuarter
//   3. 按 maxMeasure 预创建 Measure/Staff/StaffDef/Layer 对象数组
//   4. 遍历 m_voiceEvents，对 NoteSymbol/RestSymbol 创建 Note/Rest，
//      并处理 Barline（左右渲染类型）、MeterDirective（行内拍号变更）等
//   5. 处理 Slur/Tie 括号对（parenStart/parenEnd）
//   6. 处理 Words 歌词对齐（按小节将 WordsBlock 映射到 Verse/Syl）
//   7. 处理 Attachment 绑定（Tempo/Dynamic/Trill/Slur 等）
//   8. 处理 Ending 区间（Ending 对象附加到对应 Section 下的小节范围）
bool JPWABCInput::BuildMinimalDoc()
{
    m_doc->Reset();
    m_doc->SetType(Raw);
    m_doc->GenerateMEIHeader();

    Mdiv *mdiv = new Mdiv();
    mdiv->SetVisibility(Visible);
    m_doc->AddChild(mdiv);

    Score *score = new Score();
    mdiv->AddChild(score);

    Section *section = new Section();
    score->AddChild(section);

    int maxMeasureFromRenderableSymbols = 1;
    // 第一轮：创建基础音符/休止并记录连音候选、歌词锚点承载音符集合。
    for (const auto &event : m_parsedDocument.m_voiceEvents) {
        if (event.m_kind == VEK::NoteSymbol || event.m_kind == VEK::RestSymbol) {
            maxMeasureFromRenderableSymbols = std::max(maxMeasureFromRenderableSymbols, event.m_measure);
        }
    }
    int maxMeasure = std::max(1, maxMeasureFromRenderableSymbols);
    int maxStaff = 1;
    for (const auto &event : m_parsedDocument.m_voiceEvents) {
        if ((event.m_kind == VEK::NoteSymbol || event.m_kind == VEK::RestSymbol) && event.m_staff > 0) {
            maxStaff = std::max(maxStaff, event.m_staff);
        }
    }
    double beatUnitQuarter = 1.0;
    std::string pitchKeyName = "C";
    int pitchKeyFifths = 0;
    {
        const auto keyMeterIter = m_parsedDocument.m_titles.find("KeyAndMeters");
        if (keyMeterIter != m_parsedDocument.m_titles.end()) {
            const std::string &keyMeters = keyMeterIter->second.m_text;
            int parsedKeyFifths = 0;
            int parsedMeterCount = 0;
            int parsedMeterUnit = 0;
            if (ParseKeyAndMetersTitle(keyMeters, parsedKeyFifths, parsedMeterCount, parsedMeterUnit)
                && parsedMeterCount > 0 && parsedMeterUnit > 0) {
                beatUnitQuarter = 4.0 / static_cast<double>(parsedMeterUnit);
            }
            std::string parsedKeyName;
            if (ExtractKeyNameFromKeyAndMetersTitle(keyMeters, parsedKeyName)) {
                pitchKeyName = parsedKeyName;
                ParseKeyNameToFifths(parsedKeyName, pitchKeyFifths);
            }
        }
    }

    std::vector<std::vector<Layer *>> layersByMeasure;
    layersByMeasure.reserve(maxMeasure);
    std::vector<Measure *> measures;
    measures.reserve(maxMeasure);
    std::vector<data_BARRENDITION> leftBarlines(static_cast<size_t>(maxMeasure) + 1, BARRENDITION_NONE);
    std::vector<data_BARRENDITION> rightBarlines(static_cast<size_t>(maxMeasure) + 1, BARRENDITION_NONE);
    auto applyRightBarline = [&](int measureNo, data_BARRENDITION value) {
        if (measureNo <= 0 || measureNo > maxMeasure) {
            return;
        }
        data_BARRENDITION &slot = rightBarlines.at(static_cast<size_t>(measureNo));
        if (slot == BARRENDITION_rptend || slot == BARRENDITION_rptboth) {
            return;
        }
        slot = value;
    };
    auto applyLeftBarline = [&](int measureNo, data_BARRENDITION value) {
        if (measureNo <= 0 || measureNo > maxMeasure) {
            return;
        }
        data_BARRENDITION &slot = leftBarlines.at(static_cast<size_t>(measureNo));
        if (slot == BARRENDITION_rptstart || slot == BARRENDITION_rptboth) {
            return;
        }
        slot = value;
    };
    auto resolvePreviousRenderableMeasure = [&](size_t eventIndex, int fallbackMeasure) {
        for (size_t j = eventIndex; j > 0; --j) {
            const auto &prev = m_parsedDocument.m_voiceEvents.at(j - 1);
            if (prev.m_kind == VEK::NoteSymbol || prev.m_kind == VEK::RestSymbol) {
                if (prev.m_measure > 0 && prev.m_measure <= maxMeasure) {
                    return prev.m_measure;
                }
            }
        }
        return std::max(1, std::min(fallbackMeasure, maxMeasure));
    };
    auto resolveRepeatStartLeftMeasure = [&](size_t eventIndex, int fallbackMeasure) {
        bool hasRenderableBeforeInMeasure = false;
        for (size_t j = eventIndex; j > 0; --j) {
            const auto &prev = m_parsedDocument.m_voiceEvents.at(j - 1);
            if (prev.m_kind == VEK::Barline || prev.m_kind == VEK::RepeatStart || prev.m_kind == VEK::RepeatEnd
                || prev.m_kind == VEK::RepeatBoth) {
                break;
            }
            if ((prev.m_kind == VEK::NoteSymbol || prev.m_kind == VEK::RestSymbol) && prev.m_measure == fallbackMeasure) {
                hasRenderableBeforeInMeasure = true;
                break;
            }
        }
        const int target = hasRenderableBeforeInMeasure ? (fallbackMeasure + 1) : fallbackMeasure;
        return std::max(1, std::min(target, maxMeasure));
    };
    for (size_t i = 0; i < m_parsedDocument.m_voiceEvents.size(); ++i) {
        const auto &event = m_parsedDocument.m_voiceEvents.at(i);
        if (event.m_kind == VEK::RepeatStart) {
            applyLeftBarline(resolveRepeatStartLeftMeasure(i, event.m_measure), BARRENDITION_rptstart);
        }
        else if (event.m_kind == VEK::RepeatEnd) {
            const int targetMeasure = resolvePreviousRenderableMeasure(i, event.m_measure - 1);
            applyRightBarline(targetMeasure, BARRENDITION_rptend);
        }
        else if (event.m_kind == VEK::RepeatBoth) {
            const int targetMeasure = resolvePreviousRenderableMeasure(i, event.m_measure - 1);
            applyRightBarline(targetMeasure, BARRENDITION_rptend);
            applyLeftBarline(resolveRepeatStartLeftMeasure(i, event.m_measure), BARRENDITION_rptstart);
        }
        else if (event.m_kind == VEK::Barline) {
            if (event.m_text == "|]") {
                applyRightBarline(event.m_measure, BARRENDITION_end);
            }
            else if (event.m_text == "||" || event.m_text == "||/") {
                applyRightBarline(event.m_measure, BARRENDITION_dbl);
            }
        }
    }
    struct LyricSymbolAnchor {
        int m_measure = 0;
        bool m_isRest = false;
        Note *m_note = nullptr;
        Rest *m_rest = nullptr;
        double m_tstamp = 1.0;
    };
    std::vector<LyricSymbolAnchor> lyricSymbolAnchors;
    lyricSymbolAnchors.reserve(m_parsedDocument.m_voiceEvents.size() * 2);
    std::vector<int> firstLyricSymbolIndexByMeasure(static_cast<size_t>(maxMeasure) + 1, -1);
    int meterCountForMetcon = 4;
    int meterUnitForMetcon = 4;
    const auto keyMeterIterForMetcon = m_parsedDocument.m_titles.find("KeyAndMeters");
    if (keyMeterIterForMetcon != m_parsedDocument.m_titles.end()) {
        int keyFifths = 0;
        int parsedMeterCount = 0;
        int parsedMeterUnit = 0;
        if (ParseKeyAndMetersTitle(
                keyMeterIterForMetcon->second.m_text, keyFifths, parsedMeterCount, parsedMeterUnit)
            && parsedMeterCount > 0 && parsedMeterUnit > 0) {
            meterCountForMetcon = parsedMeterCount;
            meterUnitForMetcon = parsedMeterUnit;
        }
    }
    const double metconCapacityQuarter
        = static_cast<double>(meterCountForMetcon) * (4.0 / static_cast<double>(meterUnitForMetcon));
    std::unordered_map<int, std::string> meterDirectiveTextByOrder;
    for (const auto &ev : m_parsedDocument.m_voiceEvents) {
        if (ev.m_kind == VEK::MeterDirective) {
            meterDirectiveTextByOrder[ev.m_order] = ev.m_text;
        }
    }
    std::unordered_map<int, std::pair<int, int>> meterDirectiveByMeasure;
    for (const auto &indexed : m_parsedDocument.m_indexedElements) {
        if (indexed.m_kind != VEK::MeterDirective) {
            continue;
        }
        int meterCount = 0;
        int meterUnit = 0;
        const auto textIt = meterDirectiveTextByOrder.find(indexed.m_order);
        if (textIt == meterDirectiveTextByOrder.end()) {
            continue;
        }
        if (!ParseVoiceMeterDirective(textIt->second, meterCount, meterUnit)) {
            continue;
        }
        if (indexed.m_measure <= 0 || indexed.m_measure > maxMeasure) {
            continue;
        }
        if (!meterDirectiveByMeasure.contains(indexed.m_measure)) {
            meterDirectiveByMeasure.emplace(indexed.m_measure, std::make_pair(meterCount, meterUnit));
        }
    }
    if (const char *env = std::getenv("JPWABC_VOICE_CHUNK_LOG")) {
        if (env[0] == '1') {
            for (const auto &entry : meterDirectiveByMeasure) {
                LogInfo("JPWABC meter directive map (minimal): measure=%d meter=%d/%d", entry.first, entry.second.first,
                    entry.second.second);
            }
        }
    }
    for (int measureNo = 1; measureNo <= maxMeasure; ++measureNo) {
        Measure *measure = new Measure(MEASURED, measureNo);
        measure->SetN(std::to_string(measureNo));
        const data_BARRENDITION leftBarline = leftBarlines.at(static_cast<size_t>(measureNo));
        const data_BARRENDITION rightBarline = rightBarlines.at(static_cast<size_t>(measureNo));
        if (leftBarline != BARRENDITION_NONE) {
            measure->SetLeft(leftBarline);
        }
        if (rightBarline != BARRENDITION_NONE) {
            measure->SetRight(rightBarline);
        }
        std::vector<Layer *> measureLayers;
        measureLayers.reserve(maxStaff);
        for (int staffNo = 1; staffNo <= maxStaff; ++staffNo) {
            Staff *staff = new Staff(staffNo);
            Layer *layer = new Layer();
            layer->SetN(1);
            staff->AddChild(layer);
            measure->AddChild(staff);
            measureLayers.push_back(layer);
        }
        section->AddChild(measure);
        layersByMeasure.push_back(std::move(measureLayers));
        measures.push_back(measure);
    }
    auto resolveTargetLayer = [&](int measureNo, int staffNo) -> Layer * {
        if (measureNo <= 0 || measureNo > static_cast<int>(layersByMeasure.size())) {
            return nullptr;
        }
        auto &measureLayers = layersByMeasure.at(static_cast<size_t>(measureNo - 1));
        const int normalizedStaff = (staffNo > 0) ? staffNo : 1;
        if (normalizedStaff <= 0 || normalizedStaff > static_cast<int>(measureLayers.size())) {
            return measureLayers.empty() ? nullptr : measureLayers.front();
        }
        return measureLayers.at(static_cast<size_t>(normalizedStaff - 1));
    };
    auto estimateTempoMmFromTimingControl = [&]() {
        std::vector<double> candidates;
        candidates.reserve(64);
        for (size_t i = 0; i < m_parsedDocument.m_voiceEvents.size(); ++i) {
            const auto &ev = m_parsedDocument.m_voiceEvents.at(i);
            if (ev.m_kind != VEK::TimingControl || ev.m_timeDuration <= 0.0) {
                continue;
            }
            int ownerIdx = -1;
            for (size_t j = i + 1; j < m_parsedDocument.m_voiceEvents.size(); ++j) {
                const auto &cand = m_parsedDocument.m_voiceEvents.at(j);
                if (cand.m_kind == VEK::Barline || cand.m_kind == VEK::RepeatEnd || cand.m_kind == VEK::RepeatBoth
                    || cand.m_kind == VEK::RepeatStart) {
                    break;
                }
                if (cand.m_kind == VEK::NoteSymbol || cand.m_kind == VEK::RestSymbol) {
                    ownerIdx = static_cast<int>(j);
                    break;
                }
            }
            if (ownerIdx < 0) {
                for (size_t j = i; j > 0; --j) {
                    const auto &cand = m_parsedDocument.m_voiceEvents.at(j - 1);
                    if (cand.m_kind == VEK::Barline || cand.m_kind == VEK::RepeatEnd || cand.m_kind == VEK::RepeatBoth
                        || cand.m_kind == VEK::RepeatStart) {
                        break;
                    }
                    if (cand.m_kind == VEK::NoteSymbol || cand.m_kind == VEK::RestSymbol) {
                        ownerIdx = static_cast<int>(j - 1);
                        break;
                    }
                }
            }
            if (ownerIdx < 0) {
                continue;
            }
            const auto &owner = m_parsedDocument.m_voiceEvents.at(static_cast<size_t>(ownerIdx));
            const std::string ownerStripped = RemoveBalancedControlBlocks(owner.m_text);
            double ownerQuarter = ParseVoiceSymbolBeatUnitStripped(ownerStripped);
            data_DURATION explicitDur = DURATION_4;
            int explicitDots = 0;
            double explicitQuarter = 1.0;
            if (ParseVoiceExplicitDurationFromMarkersStripped(ownerStripped, explicitDur, explicitDots, explicitQuarter)) {
                ownerQuarter = explicitQuarter;
            }
            ownerQuarter = std::max(1.0 / 64.0, ownerQuarter);
            const double bpm = 60.0 * ownerQuarter / ev.m_timeDuration;
            if (std::isfinite(bpm) && bpm >= 20.0 && bpm <= 320.0) {
                candidates.push_back(bpm);
            }
        }
        if (candidates.empty()) {
            return 0.0;
        }
        std::sort(candidates.begin(), candidates.end());
        const size_t mid = candidates.size() / 2;
        if (candidates.size() % 2 == 1) {
            return std::round(candidates.at(mid));
        }
        return std::round((candidates.at(mid - 1) + candidates.at(mid)) * 0.5);
    };
    if (!measures.empty()) {
        double tempoMm = 0.0;
        data_DURATION mmUnit = DURATION_4;
        bool hasTempoFromExpression = false;
        const auto expressionIter = m_parsedDocument.m_titles.find("Expression");
        if (expressionIter != m_parsedDocument.m_titles.end()) {
            hasTempoFromExpression = ParseExpressionTempo(expressionIter->second.m_text, tempoMm, mmUnit);
        }
        if (!hasTempoFromExpression) {
            tempoMm = estimateTempoMmFromTimingControl();
            mmUnit = DURATION_4;
            if (tempoMm <= 0.0) {
                tempoMm = 88.0;
            }
        }
        if (tempoMm > 0.0) {
            Tempo *tempo = new Tempo();
            tempo->SetMm(tempoMm);
            tempo->SetMmUnit(mmUnit);
            tempo->SetTstamp(1.0);
            tempo->SetStaff(tempo->AttStaffIdent::StrToXsdPositiveIntegerList("1"));
            if (mmUnit == DURATION_4) {
                Rend *tempoGlyphRend = new Rend();
                tempoGlyphRend->SetGlyphAuth("smufl");
                Text *tempoGlyphText = new Text();
                tempoGlyphText->SetText(UTF8to32("\xEE\xB2\xA5"));
                tempoGlyphRend->AddChild(tempoGlyphText);
                tempo->AddChild(tempoGlyphRend);
            }
            std::ostringstream mmText;
            if (std::fabs(tempoMm - std::round(tempoMm)) < 1.0e-6) {
                mmText << " = " << static_cast<int>(std::lround(tempoMm));
            }
            else {
                mmText << " = " << std::fixed << std::setprecision(2) << tempoMm;
                std::string mmTextStr = mmText.str();
                while (!mmTextStr.empty() && mmTextStr.back() == '0') mmTextStr.pop_back();
                if (!mmTextStr.empty() && mmTextStr.back() == '.') mmTextStr.pop_back();
                mmText.str(std::string());
                mmText.clear();
                mmText << mmTextStr;
            }
            Text *tempoValueText = new Text();
            tempoValueText->SetText(UTF8to32(mmText.str()));
            tempo->AddChild(tempoValueText);
            measures.front()->InsertChild(tempo, 0);
        }
    }

    Note *lastEmittedNote = nullptr;
    int tiePairCountGenerated = 0;
    int graceNoteCountGenerated = 0;
    int graceAttachPairCountGenerated = 0;
    struct PendingParenContext {
        bool m_decorative = false;
        std::string m_startId;
        int m_noteCount = 0;
        std::string m_startSignature;
        std::string m_endSignature;
    };
    std::vector<PendingParenContext> pendingParenStack;
    Note *lastMainNote = nullptr;
    int lastMainNoteMeasure = 0;
    Layer *beamLayer = nullptr;
    int beamMeasureNo = 0;
    double beamBeatProgressQuarter = 0.0;
    std::vector<Note *> pendingBeamNotes;
    std::vector<VoiceRenderableAtom> pendingGracePrefixAtoms;
    std::vector<VoiceRenderableAtom> pendingGraceSuffixAtoms;
    Layer *pendingQuarterRestLayer = nullptr;
    int pendingQuarterRestMeasure = 0;
    double pendingQuarterRestSum = 0.0;
    struct EndingRange {
        int m_startMeasure = 0;
        int m_endMeasure = 0;
        std::string m_number;
    };
    struct EndingLabelPoint {
        int m_measure = 0;
        int m_order = 0;
        std::string m_number;
    };
    std::vector<EndingRange> endingRanges;
    std::vector<EndingLabelPoint> endingLabels;
    int repeatEndMeasureFromEvents = 0;
    const SectionBlock *voiceSection = nullptr;
    const auto voiceSectionIter = m_parsedDocument.m_sections.find("Voice");
    if (voiceSectionIter != m_parsedDocument.m_sections.end()) {
        voiceSection = &voiceSectionIter->second;
    }
    auto isDecorativeParenOpen = [&](const ParsedDocument::ParsedVoiceEvent &event) -> bool {
        if (!voiceSection) {
            return false;
        }
        const int lineIndex = event.m_lineNo - voiceSection->m_startLine - 1;
        if (lineIndex < 0 || lineIndex >= static_cast<int>(voiceSection->m_rawLines.size())) {
            return false;
        }
        const std::string &rawLine = voiceSection->m_rawLines.at(static_cast<size_t>(lineIndex));
        if (event.m_column <= 0 || event.m_column > static_cast<int>(rawLine.size())) {
            return false;
        }
        size_t scan = static_cast<size_t>(event.m_column);
        while (scan < rawLine.size()) {
            if (rawLine.at(scan) == '{') {
                const size_t closePos = rawLine.find('}', scan + 1);
                if (closePos == std::string::npos) {
                    return false;
                }
                const std::string payload = TrimCopy(rawLine.substr(scan + 1, closePos - scan - 1));
                if (payload.size() >= 2 && payload.rfind("C:", 0) == 0) {
                    scan = closePos + 1;
                    continue;
                }
                return false;
            }
            return std::isspace(static_cast<unsigned char>(rawLine.at(scan))) != 0;
        }
        return true;
    };
    auto noteSignatureFromAtom = [](const VoiceRenderableAtom &atom) {
        std::ostringstream oss;
        oss << atom.m_scaleDegree << ":" << atom.m_octaveShift << ":" << atom.m_accidental;
        return oss.str();
    };
    auto openParenContext = [&](bool decorative) {
        PendingParenContext context;
        context.m_decorative = decorative;
        pendingParenStack.push_back(context);
    };
    auto closeParenContext = [&]() {
        if (pendingParenStack.empty()) {
            return;
        }
        PendingParenContext context = pendingParenStack.back();
        pendingParenStack.pop_back();
        if (!context.m_decorative && !context.m_startId.empty() && lastMainNote
            && ("#" + lastMainNote->GetID() != context.m_startId)) {
            const int ownerMeasure = std::clamp(lastMainNoteMeasure, 1, maxMeasure);
            const bool samePitchWithMiddleNotes = (context.m_noteCount >= 3 && !context.m_startSignature.empty()
                && context.m_startSignature == context.m_endSignature);
            if (context.m_noteCount == 2 || samePitchWithMiddleNotes) {
                Slur *slur = new Slur();
                slur->SetStartid(context.m_startId);
                slur->SetEndid("#" + lastMainNote->GetID());
                measures.at(static_cast<size_t>(ownerMeasure - 1))->AddChild(slur);
            }
            else {
                Tie *tie = new Tie();
                tie->SetStartid(context.m_startId);
                tie->SetEndid("#" + lastMainNote->GetID());
                measures.at(static_cast<size_t>(ownerMeasure - 1))->AddChild(tie);
                ++tiePairCountGenerated;
            }
        }
    };
    auto flushPendingBeam = [&]() {
        if (!beamLayer || pendingBeamNotes.empty()) {
            pendingBeamNotes.clear();
            return;
        }
        if (pendingBeamNotes.size() == 1) {
            beamLayer->AddChild(pendingBeamNotes.front());
            pendingBeamNotes.clear();
            return;
        }
        Beam *beam = new Beam();
        for (Note *note : pendingBeamNotes) {
            beam->AddChild(note);
        }
        beamLayer->AddChild(beam);
        pendingBeamNotes.clear();
    };
    struct ActiveTupletContext {
        Tuplet *m_tuplet = nullptr;
        Layer *m_layer = nullptr;
    };
    std::vector<ActiveTupletContext> activeTupletStack;
    auto defaultTupletNumbase = [](int tupletNum) {
        switch (tupletNum) {
            case 2:
            case 4:
            case 8:
            case 9:
                return 3;
            default:
                return 2;
        }
    };
    auto getCurrentTupletForLayer = [&](Layer *layer) -> Tuplet * {
        if (activeTupletStack.empty()) {
            return nullptr;
        }
        ActiveTupletContext &top = activeTupletStack.back();
        if (top.m_layer != layer) {
            return nullptr;
        }
        return top.m_tuplet;
    };
    auto openTupletContext = [&](Layer *layer, int groupSize) {
        if (!layer || groupSize <= 1) {
            return;
        }
        flushPendingBeam();
        Tuplet *tuplet = new Tuplet();
        tuplet->SetNum(groupSize);
        tuplet->SetNumbase(defaultTupletNumbase(groupSize));
        Tuplet *parentTuplet = getCurrentTupletForLayer(layer);
        if (parentTuplet) {
            parentTuplet->AddChild(tuplet);
        }
        else {
            layer->AddChild(tuplet);
        }
        ActiveTupletContext ctx;
        ctx.m_tuplet = tuplet;
        ctx.m_layer = layer;
        activeTupletStack.push_back(ctx);
    };
    auto closeTupletContext = [&](Layer *layer) {
        if (activeTupletStack.empty()) {
            return;
        }
        ActiveTupletContext &top = activeTupletStack.back();
        if (top.m_layer != layer) {
            return;
        }
        activeTupletStack.pop_back();
    };
    auto getTupletScaleForLayer = [&](Layer *layer) -> double {
        if (!layer) {
            return 1.0;
        }
        double scale = 1.0;
        for (const auto &ctx : activeTupletStack) {
            if (ctx.m_layer != layer || !ctx.m_tuplet || !ctx.m_tuplet->HasNum() || !ctx.m_tuplet->HasNumbase()) {
                continue;
            }
            const int num = ctx.m_tuplet->GetNum();
            const int numbase = ctx.m_tuplet->GetNumbase();
            if (num > 0 && numbase > 0) {
                scale *= static_cast<double>(numbase) / static_cast<double>(num);
            }
        }
        return scale;
    };
    int pendingTupletGroupSizeFromEvent = 0;
    auto resetBeamBeatProgress = [&](int measureNo) {
        beamMeasureNo = measureNo;
        beamBeatProgressQuarter = 0.0;
    };
    auto normalizeBeatProgress = [&]() {
        if (beatUnitQuarter <= 0.0) {
            return;
        }
        const double wrapped = std::fmod(beamBeatProgressQuarter, beatUnitQuarter);
        if (std::fabs(wrapped) < 1e-6 || std::fabs(wrapped - beatUnitQuarter) < 1e-6) {
            beamBeatProgressQuarter -= wrapped;
        }
    };
    auto advanceBeatProgress = [&](double quarterDuration) {
        beamBeatProgressQuarter += quarterDuration;
        normalizeBeatProgress();
    };
    auto beatOffsetQuarter = [&]() -> double {
        if (beatUnitQuarter <= 0.0) {
            return 0.0;
        }
        const double wrapped = std::fmod(beamBeatProgressQuarter, beatUnitQuarter);
        if (std::fabs(wrapped) < 1e-6 || std::fabs(wrapped - beatUnitQuarter) < 1e-6) {
            return 0.0;
        }
        return wrapped;
    };
    static constexpr int kJpwabcPpq = 480;
    auto quarterToPpq = [&](double quarter) -> int {
        const double clamped = std::max(0.0, quarter);
        return std::max(1, static_cast<int>(std::lround(clamped * static_cast<double>(kJpwabcPpq))));
    };
    auto quarterOffsetToTstamp = [&](double quarterOffset) -> double {
        const double beatUnit = (beatUnitQuarter > 0.0) ? beatUnitQuarter : 1.0;
        const double tstamp = 1.0 + (quarterOffset / beatUnit);
        return std::max(1.0, tstamp);
    };
    std::unordered_map<int, double> measureProgressQuarterByNo;
    auto flushPendingQuarterRests = [&]() {
        if (!pendingQuarterRestLayer || pendingQuarterRestSum <= 1e-6) {
            pendingQuarterRestLayer = nullptr;
            pendingQuarterRestMeasure = 0;
            pendingQuarterRestSum = 0.0;
            return;
        }
        while (pendingQuarterRestSum >= 4.0 - 1e-6) {
            Rest *rest = new Rest();
            rest->SetDur(DURATION_1);
            rest->SetDurPpq(quarterToPpq(4.0));
            pendingQuarterRestLayer->AddChild(rest);
            pendingQuarterRestSum -= 4.0;
        }
        while (pendingQuarterRestSum >= 2.0 - 1e-6) {
            Rest *rest = new Rest();
            rest->SetDur(DURATION_2);
            rest->SetDurPpq(quarterToPpq(2.0));
            pendingQuarterRestLayer->AddChild(rest);
            pendingQuarterRestSum -= 2.0;
        }
        while (pendingQuarterRestSum >= 1.0 - 1e-6) {
            Rest *rest = new Rest();
            rest->SetDur(DURATION_4);
            rest->SetDurPpq(quarterToPpq(1.0));
            pendingQuarterRestLayer->AddChild(rest);
            pendingQuarterRestSum -= 1.0;
        }
        pendingQuarterRestLayer = nullptr;
        pendingQuarterRestMeasure = 0;
        pendingQuarterRestSum = 0.0;
    };
    auto normalizeEndingNumber = [&](const std::string &raw) -> std::string {
        std::string out;
        out.reserve(raw.size());
        for (const char ch : raw) {
            if (ch >= '0' && ch <= '9') {
                out.push_back(ch);
            }
            else if (ch == '.' || ch == ',' || ch == ';' || std::isspace(static_cast<unsigned char>(ch))) {
                if (!out.empty() && out.back() != ',') {
                    out.push_back(',');
                }
            }
            else {
                break;
            }
        }
        while (!out.empty() && out.back() == ',') {
            out.pop_back();
        }
        return out;
    };
    auto parseGraceAtomsFromMarker = [&](const std::string &markerText, bool suffixMode) {
        std::vector<VoiceRenderableAtom> atoms;
        if (markerText.size() < 2 || markerText.front() != '[' || markerText.back() != ']') {
            return atoms;
        }
        std::string payload = TrimCopy(markerText.substr(1, markerText.size() - 2));
        if (suffixMode && !payload.empty() && (payload.front() == 'h' || payload.front() == 'H')) {
            payload.erase(payload.begin());
        }
        payload = TrimCopy(payload);
        if (payload.empty()) {
            return atoms;
        }
        atoms = ParseVoiceRenderableAtoms(payload);
        atoms.erase(std::remove_if(atoms.begin(), atoms.end(), [](const VoiceRenderableAtom &atom) { return atom.m_isRest; }),
            atoms.end());
        return atoms;
    };
    auto emitNoteFromAtom = [&](const VoiceRenderableAtom &atom, data_DURATION duration, bool asGrace) -> Note * {
        Note *note = new Note();
        note->SetDur(asGrace ? DURATION_8 : duration);
        data_PITCHNAME resolvedPname = atom.m_isCrossHeadNote ? PITCHNAME_c : PitchNameFromScaleDegree(atom.m_scaleDegree);
        int resolvedOct = atom.m_isCrossHeadNote ? 4 : (4 + atom.m_octaveShift);
        bool usedConvertedPitch = false;
        int targetAlter = atom.m_accidental;
        int keyAlter = 0;
        #if VRV_HAS_JPW_PITCH_CONVERT
        if (!atom.m_isCrossHeadNote) {
            JPWFixedPitch convertedPitch;
            if (ConvertSolmizationToFixedPitch(pitchKeyName, atom.m_scaleDegree, atom.m_accidental, atom.m_octaveShift * 12,
                    JPWSolmizationMode::MovableDoMajor, JPWSpellingPreference::AutoByKey, convertedPitch, nullptr)) {
                usedConvertedPitch = true;
                resolvedPname = PitchNameFromChar(convertedPitch.m_pname);
                resolvedOct = convertedPitch.m_oct;
                targetAlter = convertedPitch.m_accidAlter;
                keyAlter = KeyAlterForPname(resolvedPname, pitchKeyFifths);
            }
        }
        #endif
        note->SetPname(resolvedPname);
        note->SetOct(resolvedOct);
        if (atom.m_isCrossHeadNote) {
            data_HEADSHAPE headShape;
            headShape.SetHeadShapeList(HEADSHAPE_list_x);
            note->SetHeadShape(headShape);
        }

        int writtenAlter = 0;
        bool shouldWriteAccid = false;
        if (atom.m_hasExplicitAccidental) {
            shouldWriteAccid = true;
            writtenAlter = atom.m_accidental;
        }
        else if (usedConvertedPitch) {
            if (targetAlter != keyAlter) {
                shouldWriteAccid = true;
                writtenAlter = targetAlter;
            }
        }
        else if (atom.m_accidental != 0) {
            shouldWriteAccid = true;
            writtenAlter = atom.m_accidental;
        }
        if (shouldWriteAccid) {
            data_ACCIDENTAL_WRITTEN accidWritten = ACCIDENTAL_WRITTEN_NONE;
            if (AccidentalFromAlter(writtenAlter, accidWritten)) {
                Accid *accid = new Accid();
                accid->SetAccid(accidWritten);
                note->AddChild(accid);
            }
        }
        if (asGrace) {
            note->SetGrace(GRACE_unacc);
            ++graceNoteCountGenerated;
        }
        else {
            lastEmittedNote = note;
        }
        return note;
    };
    auto emitGraceSequence = [&](Layer *targetLayer, const std::vector<VoiceRenderableAtom> &atoms)
        -> std::pair<Note *, Note *> {
        Note *firstGrace = nullptr;
        Note *lastGrace = nullptr;
        std::vector<Note *> graceNotes;
        for (const auto &atom : atoms) {
            if (atom.m_isRest) {
                continue;
            }
            Note *grace = emitNoteFromAtom(atom, DURATION_8, true);
            graceNotes.push_back(grace);
            if (!firstGrace) {
                firstGrace = grace;
            }
            lastGrace = grace;
        }
        if (graceNotes.size() == 1) {
            targetLayer->AddChild(graceNotes.front());
        }
        else if (graceNotes.size() > 1) {
            Beam *beam = new Beam();
            for (Note *grace : graceNotes) {
                beam->AddChild(grace);
            }
            targetLayer->AddChild(beam);
        }
        return { firstGrace, lastGrace };
    };
    std::unordered_map<int, double> explicitTimingByOrder;
    std::vector<std::string> pendingVoiceTechniqueTokens;
    auto applyTechniqueTokenToNote = [&](const std::string &token, Note *anchor, Measure *ownerMeasure) {
        if (!anchor || !ownerMeasure) {
            return;
        }
        if (token == "BoYin" || token == "BoYin-down") {
            Mordent *mordent = new Mordent();
            mordent->SetStartid("#" + anchor->GetID());
            mordent->SetForm((token == "BoYin") ? mordentLog_FORM_upper : mordentLog_FORM_lower);
            ownerMeasure->AddChild(mordent);
            return;
        }
        if (token == "ChanYin") {
            Trill *trill = new Trill();
            trill->SetStartid("#" + anchor->GetID());
            ownerMeasure->AddChild(trill);
            return;
        }
        if (token == "ZhongYin" || token == "DunYin" || token == "BaoChiYin" || token == "RenYiYanChang") {
            Artic *artic = new Artic();
            if (token == "ZhongYin") {
                artic->SetArtic({ ARTICULATION_acc });
            }
            else if (token == "DunYin") {
                artic->SetArtic({ ARTICULATION_stacciss });
            }
            else {
                artic->SetArtic({ ARTICULATION_ten });
            }
            anchor->AddChild(artic);
        }
    };
    for (size_t i = 0; i < m_parsedDocument.m_voiceEvents.size(); ++i) {
        const auto &ev = m_parsedDocument.m_voiceEvents.at(i);
        if (ev.m_kind != VEK::TimingControl || ev.m_timeDuration <= 0.0) {
            continue;
        }
        int nextIdx = -1;
        for (size_t j = i + 1; j < m_parsedDocument.m_voiceEvents.size(); ++j) {
            const auto &cand = m_parsedDocument.m_voiceEvents.at(j);
            if (cand.m_kind == VEK::Barline || cand.m_kind == VEK::RepeatEnd || cand.m_kind == VEK::RepeatBoth
                || cand.m_kind == VEK::RepeatStart) {
                break;
            }
            if (cand.m_kind == VEK::RestSymbol && !IsPlainRestLikeSymbol(cand.m_text)) {
                nextIdx = static_cast<int>(j);
                break;
            }
        }
        if (nextIdx >= 0) {
            const auto &owner = m_parsedDocument.m_voiceEvents.at(static_cast<size_t>(nextIdx));
            explicitTimingByOrder[owner.m_order] = ev.m_timeDuration;
            continue;
        }
        for (size_t j = i; j > 0; --j) {
            const auto &cand = m_parsedDocument.m_voiceEvents.at(j - 1);
            if (cand.m_kind == VEK::Barline || cand.m_kind == VEK::RepeatEnd || cand.m_kind == VEK::RepeatBoth
                || cand.m_kind == VEK::RepeatStart) {
                break;
            }
            if (cand.m_kind == VEK::RestSymbol && !IsPlainRestLikeSymbol(cand.m_text)) {
                explicitTimingByOrder[cand.m_order] = ev.m_timeDuration;
                break;
            }
        }
    }
    for (const auto &event : m_parsedDocument.m_voiceEvents) {
        if (event.m_kind == VEK::EndingStart || event.m_kind == VEK::EndingEnd) {
            continue;
        }
        if (event.m_kind == VEK::EndingLabel) {
            const std::string normalized = normalizeEndingNumber(event.m_text);
            if (!normalized.empty()) {
                if (!endingLabels.empty() && endingLabels.back().m_measure == event.m_measure) {
                    endingLabels.back().m_number = normalized;
                    endingLabels.back().m_order = event.m_order;
                }
                else {
                    EndingLabelPoint point;
                    point.m_measure = std::max(1, event.m_measure);
                    point.m_order = event.m_order;
                    point.m_number = normalized;
                    endingLabels.push_back(point);
                }
            }
            continue;
        }
        if (event.m_kind == VEK::RepeatEnd || event.m_kind == VEK::RepeatBoth) {
            repeatEndMeasureFromEvents = std::max(repeatEndMeasureFromEvents, event.m_measure);
        }
        if (event.m_kind == VEK::TimingControl) {
            continue;
        }
        if (event.m_kind == VEK::GracePrefix) {
            pendingGracePrefixAtoms = parseGraceAtomsFromMarker(event.m_text, false);
            continue;
        }
        if (event.m_kind == VEK::GraceSuffix) {
            pendingGraceSuffixAtoms = parseGraceAtomsFromMarker(event.m_text, true);
            continue;
        }
        if (event.m_kind == VEK::TupletStart) {
            int groupSize = 0;
            if (ParseVoiceTupletStart(event.m_text, groupSize) && groupSize > 1) {
                pendingTupletGroupSizeFromEvent = groupSize;
            }
            continue;
        }
        if (event.m_kind == VEK::Control) {
            if (event.m_text.rfind("{(,", 0) == 0) {
                openParenContext(false);
                continue;
            }
            const std::vector<std::string> controlTokens = ExtractVoiceTechniqueTokens(event.m_text);
            pendingVoiceTechniqueTokens.insert(
                pendingVoiceTechniqueTokens.end(), controlTokens.begin(), controlTokens.end());
            continue;
        }
        if (event.m_kind == VEK::OtherSymbol) {
            if (event.m_text == "(") {
                openParenContext(isDecorativeParenOpen(event));
                continue;
            }
            if (event.m_text == ")") {
                closeParenContext();
                continue;
            }
            continue;
        }
        if (event.m_measure <= 0 || event.m_measure > static_cast<int>(layersByMeasure.size())) {
            continue;
        }
        Layer *targetLayer = resolveTargetLayer(event.m_measure, event.m_staff);
        if (!targetLayer) {
            continue;
        }
        if (beamLayer != targetLayer) {
            flushPendingQuarterRests();
            flushPendingBeam();
            beamLayer = targetLayer;
            resetBeamBeatProgress(event.m_measure);
        }
        if (beamMeasureNo != event.m_measure) {
            flushPendingQuarterRests();
            flushPendingBeam();
            resetBeamBeatProgress(event.m_measure);
        }
        if (event.m_kind != VEK::NoteSymbol && event.m_kind != VEK::RestSymbol && event.m_kind != VEK::OtherSymbol) {
            continue;
        }

        std::string symbolText = event.m_text;
        size_t leadingIndex = 0;
        while (leadingIndex < symbolText.size()
            && std::isspace(static_cast<unsigned char>(symbolText.at(leadingIndex))) != 0) {
            ++leadingIndex;
        }
        while (leadingIndex < symbolText.size() && symbolText.at(leadingIndex) == ')') {
            closeParenContext();
            ++leadingIndex;
            while (leadingIndex < symbolText.size()
                && std::isspace(static_cast<unsigned char>(symbolText.at(leadingIndex))) != 0) {
                ++leadingIndex;
            }
        }
        if (leadingIndex > 0) {
            symbolText = symbolText.substr(leadingIndex);
        }
        const VoiceTechniquePlacement inlineTechniquePlacement = BuildVoiceTechniquePlacement(symbolText);
        size_t noteTechniqueCursor = 0;
        std::vector<VoiceRenderableAtom> atoms = ParseVoiceRenderableAtoms(symbolText);
        if (atoms.empty() && event.m_kind == VEK::RestSymbol) {
            VoiceRenderableAtom atom;
            atom.m_isRest = true;
            atoms.push_back(atom);
        }
        if (atoms.empty()) {
            continue;
        }
        const bool hasLocalDurationMarkers = std::any_of(atoms.begin(), atoms.end(),
            [](const VoiceRenderableAtom &atom) { return !atom.m_durationMarkers.empty(); });

        data_DURATION duration = DURATION_4;
        int symbolDots = 0;
        double symbolQuarter = 1.0;
        const std::string strippedToken = RemoveBalancedControlBlocks(symbolText);
        const bool allowTokenExplicitDuration = !(hasLocalDurationMarkers && atoms.size() > 1);
        const bool hasTokenExplicitDuration = allowTokenExplicitDuration
            && ParseVoiceExplicitDurationFromMarkersStripped(strippedToken, duration, symbolDots, symbolQuarter);
        if (!hasTokenExplicitDuration) {
            const int dotCountToken = static_cast<int>(std::count(strippedToken.begin(), strippedToken.end(), '.'));
            const double symbolQuarterHint = ParseVoiceSymbolBeatUnitStripped(strippedToken);
            double effectiveQuarterHint = symbolQuarterHint;
            const bool isPlainRestSymbol = (event.m_kind == VEK::RestSymbol) && IsPlainRestLikeSymbolStripped(strippedToken);
            const auto timingIt = explicitTimingByOrder.find(event.m_order);
            if (event.m_kind == VEK::RestSymbol && !isPlainRestSymbol && timingIt != explicitTimingByOrder.end()
                && timingIt->second > 0.0) {
                effectiveQuarterHint = timingIt->second;
            }
            const int maxDotsByToken = std::clamp(dotCountToken, 0, 2);
            QuantizedDuration q
                = QuantizeQuarterDurationPolicy(std::max(1.0 / 64.0, effectiveQuarterHint), maxDotsByToken);
            if (maxDotsByToken > 0 && q.m_dots < maxDotsByToken) {
                const QuantizedDuration symbolQ
                    = QuantizeQuarterDurationPolicy(std::max(1.0 / 64.0, symbolQuarterHint), maxDotsByToken);
                if (symbolQ.m_dots >= maxDotsByToken) {
                    q = symbolQ;
                }
            }
            duration = q.m_dur;
            symbolDots = q.m_dots;
            symbolQuarter = q.m_quarter;
        }

        auto resolveAtomDuration = [&](const VoiceRenderableAtom &atom, data_DURATION &atomDuration, int &atomDots,
                                   double &atomQuarter) {
            atomDuration = duration;
            atomDots = symbolDots;
            atomQuarter = symbolQuarter;
            if (atom.m_durationMarkers.empty()) {
                return;
            }
            data_DURATION localDuration = DURATION_4;
            int localDots = 0;
            double localQuarter = 1.0;
            if (ParseVoiceExplicitDurationFromMarkersStripped(
                    atom.m_durationMarkers, localDuration, localDots, localQuarter)) {
                atomDuration = localDuration;
                atomDots = localDots;
                atomQuarter = localQuarter;
                return;
            }
            const int dotCountLocal
                = std::clamp(static_cast<int>(std::count(atom.m_durationMarkers.begin(), atom.m_durationMarkers.end(), '.')),
                    0, 2);
            const double quarterHint = ParseVoiceSymbolBeatUnitStripped(atom.m_durationMarkers);
            const QuantizedDuration q
                = QuantizeQuarterDurationPolicy(std::max(1.0 / 64.0, quarterHint), dotCountLocal);
            atomDuration = q.m_dur;
            atomDots = q.m_dots;
            atomQuarter = q.m_quarter;
        };

        bool tupletOpenedFromEvent = false;
        if (pendingTupletGroupSizeFromEvent > 1) {
            openTupletContext(targetLayer, pendingTupletGroupSizeFromEvent);
            pendingTupletGroupSizeFromEvent = 0;
            tupletOpenedFromEvent = true;
        }
        int activeChordGroupId = 0;
        Chord *activeChord = nullptr;
        Note *chordAnchorNote = nullptr;
        for (size_t atomIndex = 0; atomIndex < atoms.size(); ++atomIndex) {
            const auto &atom = atoms.at(atomIndex);
            data_DURATION atomDuration = duration;
            int atomDots = symbolDots;
            double atomQuarter = symbolQuarter;
            resolveAtomDuration(atom, atomDuration, atomDots, atomQuarter);
            const bool inChord = (atom.m_chordGroupId > 0);
            const bool chordStart = inChord && (atom.m_chordGroupId != activeChordGroupId);
            const bool chordEnd = inChord
                && (atomIndex + 1 >= atoms.size() || atoms.at(atomIndex + 1).m_chordGroupId != atom.m_chordGroupId);
            if (atom.m_tupletStartGroupSize > 1) {
                openTupletContext(targetLayer, atom.m_tupletStartGroupSize);
            }
            if (atom.m_parenStart) {
                openParenContext(false);
            }
            if (atom.m_isRest) {
                activeChordGroupId = 0;
                activeChord = nullptr;
                chordAnchorNote = nullptr;
                flushPendingBeam();
                const bool canMergeQuarterRests
                    = (atomDuration == DURATION_4 && atomDots == 0 && std::fabs(atomQuarter - 1.0) <= 1e-6);
                if (canMergeQuarterRests) {
                    if (pendingQuarterRestLayer && (pendingQuarterRestLayer != targetLayer
                            || pendingQuarterRestMeasure != event.m_measure)) {
                        flushPendingQuarterRests();
                    }
                    if (!pendingQuarterRestLayer) {
                        pendingQuarterRestLayer = targetLayer;
                        pendingQuarterRestMeasure = event.m_measure;
                        pendingQuarterRestSum = 0.0;
                    }
                    if (firstLyricSymbolIndexByMeasure.at(static_cast<size_t>(event.m_measure)) < 0) {
                        firstLyricSymbolIndexByMeasure.at(static_cast<size_t>(event.m_measure))
                            = static_cast<int>(lyricSymbolAnchors.size());
                    }
                    LyricSymbolAnchor restAnchor;
                    restAnchor.m_measure = event.m_measure;
                    restAnchor.m_isRest = true;
                    restAnchor.m_tstamp = quarterOffsetToTstamp(measureProgressQuarterByNo[event.m_measure]);
                    lyricSymbolAnchors.push_back(restAnchor);
                    pendingQuarterRestSum += atomQuarter;
                    if (pendingQuarterRestSum >= 4.0 - 1e-6) {
                        flushPendingQuarterRests();
                    }
                    advanceBeatProgress(atomQuarter);
                    measureProgressQuarterByNo[event.m_measure] += atomQuarter;
                    continue;
                }
                flushPendingQuarterRests();
                Rest *rest = new Rest();
                rest->SetDur(atomDuration);
                if (atomDots > 0) rest->SetDots(atomDots);
                rest->SetDurPpq(quarterToPpq(atomQuarter * getTupletScaleForLayer(targetLayer)));
                Tuplet *currentTuplet = getCurrentTupletForLayer(targetLayer);
                if (currentTuplet) {
                    currentTuplet->AddChild(rest);
                }
                else {
                    targetLayer->AddChild(rest);
                }
                if (firstLyricSymbolIndexByMeasure.at(static_cast<size_t>(event.m_measure)) < 0) {
                    firstLyricSymbolIndexByMeasure.at(static_cast<size_t>(event.m_measure))
                        = static_cast<int>(lyricSymbolAnchors.size());
                }
                LyricSymbolAnchor restAnchor;
                restAnchor.m_measure = event.m_measure;
                restAnchor.m_isRest = true;
                restAnchor.m_rest = rest;
                restAnchor.m_tstamp = quarterOffsetToTstamp(measureProgressQuarterByNo[event.m_measure]);
                lyricSymbolAnchors.push_back(restAnchor);
                advanceBeatProgress(atomQuarter);
                measureProgressQuarterByNo[event.m_measure] += atomQuarter;
                continue;
            }

            flushPendingQuarterRests();
            Note *prefixLastGrace = nullptr;
            if (!pendingGracePrefixAtoms.empty() && (!inChord || chordStart)) {
                flushPendingBeam();
                const auto [prefixFirstGrace, prefixTailGrace]
                    = emitGraceSequence(targetLayer, pendingGracePrefixAtoms);
                (void)prefixFirstGrace;
                prefixLastGrace = prefixTailGrace;
                pendingGracePrefixAtoms.clear();
            }

            Note *note = emitNoteFromAtom(atom, atomDuration, false);
            if (atomDots > 0) note->SetDots(atomDots);
            note->SetDurPpq(quarterToPpq(atomQuarter * getTupletScaleForLayer(targetLayer)));
            if (inChord) {
                if (chordStart) {
                    flushPendingBeam();
                    activeChordGroupId = atom.m_chordGroupId;
                    activeChord = new Chord();
                    activeChord->SetDur(atomDuration);
                    if (atomDots > 0) {
                        activeChord->SetDots(atomDots);
                    }
                    activeChord->SetDurPpq(quarterToPpq(atomQuarter * getTupletScaleForLayer(targetLayer)));
                    Tuplet *currentTuplet = getCurrentTupletForLayer(targetLayer);
                    if (currentTuplet) {
                        currentTuplet->AddChild(activeChord);
                    }
                    else {
                        targetLayer->AddChild(activeChord);
                    }
                    chordAnchorNote = note;
                }
                if (activeChord) {
                    activeChord->AddChild(note);
                }
            }
            else {
                activeChordGroupId = 0;
                activeChord = nullptr;
                chordAnchorNote = nullptr;
            }
            Note *mainNoteRef = (inChord && chordAnchorNote) ? chordAnchorNote : note;
            std::vector<std::string> noteTechniqueTokens;
            if (!pendingVoiceTechniqueTokens.empty()) {
                noteTechniqueTokens.insert(
                    noteTechniqueTokens.end(), pendingVoiceTechniqueTokens.begin(), pendingVoiceTechniqueTokens.end());
                pendingVoiceTechniqueTokens.clear();
            }
            if (noteTechniqueCursor < inlineTechniquePlacement.m_beforeNotes.size()) {
                const auto &inlineTokens = inlineTechniquePlacement.m_beforeNotes.at(noteTechniqueCursor);
                noteTechniqueTokens.insert(noteTechniqueTokens.end(), inlineTokens.begin(), inlineTokens.end());
            }
            ++noteTechniqueCursor;
            Measure *ownerMeasure = measures.at(static_cast<size_t>(event.m_measure - 1));
            for (const std::string &token : noteTechniqueTokens) {
                applyTechniqueTokenToNote(token, mainNoteRef, ownerMeasure);
            }
            for (auto &context : pendingParenStack) {
                if (context.m_decorative) {
                    continue;
                }
                const std::string noteSignature = noteSignatureFromAtom(atom);
                ++context.m_noteCount;
                if (context.m_startId.empty()) {
                    context.m_startId = "#" + mainNoteRef->GetID();
                    context.m_startSignature = noteSignature;
                }
                context.m_endSignature = noteSignature;
            }
            lastMainNote = mainNoteRef;
            lastMainNoteMeasure = event.m_measure;
            if (atom.m_parenEnd) {
                closeParenContext();
            }
            const bool inActiveTuplet = (getCurrentTupletForLayer(targetLayer) != nullptr);
                const bool beamCandidate
                    = (atomDuration == DURATION_8 || atomDuration == DURATION_16 || atomDuration == DURATION_32);
            if (!inChord && beamCandidate && !inActiveTuplet) {
                const double offset = beatOffsetQuarter();
                    if (!pendingBeamNotes.empty() && ((offset + atomQuarter) - beatUnitQuarter) > 1e-6) {
                    flushPendingBeam();
                }
                pendingBeamNotes.push_back(note);
            }
            else {
                flushPendingBeam();
                Tuplet *currentTuplet = getCurrentTupletForLayer(targetLayer);
                if (currentTuplet) {
                    currentTuplet->AddChild(note);
                }
                else {
                    targetLayer->AddChild(note);
                }
            }
            if (firstLyricSymbolIndexByMeasure.at(static_cast<size_t>(event.m_measure)) < 0) {
                firstLyricSymbolIndexByMeasure.at(static_cast<size_t>(event.m_measure))
                    = static_cast<int>(lyricSymbolAnchors.size());
            }
            if (!inChord || chordStart) {
                LyricSymbolAnchor noteAnchor;
                noteAnchor.m_measure = event.m_measure;
                noteAnchor.m_isRest = false;
                noteAnchor.m_note = mainNoteRef;
                noteAnchor.m_tstamp = quarterOffsetToTstamp(measureProgressQuarterByNo[event.m_measure]);
                lyricSymbolAnchors.push_back(noteAnchor);
            }

            if (prefixLastGrace) {
                Slur *slur = new Slur();
                slur->SetStartid("#" + prefixLastGrace->GetID());
                slur->SetEndid("#" + mainNoteRef->GetID());
                measures.at(static_cast<size_t>(event.m_measure - 1))->AddChild(slur);
                ++graceAttachPairCountGenerated;
            }

            if (!pendingGraceSuffixAtoms.empty() && (!inChord || chordEnd)) {
                flushPendingBeam();
                const auto [suffixFirstGrace, suffixLastGrace]
                    = emitGraceSequence(targetLayer, pendingGraceSuffixAtoms);
                (void)suffixLastGrace;
                if (suffixFirstGrace) {
                    Slur *slur = new Slur();
                    slur->SetStartid("#" + mainNoteRef->GetID());
                    slur->SetEndid("#" + suffixFirstGrace->GetID());
                    measures.at(static_cast<size_t>(event.m_measure - 1))->AddChild(slur);
                    ++graceAttachPairCountGenerated;
                }
                pendingGraceSuffixAtoms.clear();
            }
            if (!inChord || chordEnd) {
                advanceBeatProgress(atomQuarter);
                measureProgressQuarterByNo[event.m_measure] += atomQuarter;
                if (beatOffsetQuarter() <= 1e-6) {
                    flushPendingBeam();
                }
            }
            if (chordEnd) {
                activeChordGroupId = 0;
                activeChord = nullptr;
                chordAnchorNote = nullptr;
            }
            if (atom.m_tupletEnd) {
                closeTupletContext(targetLayer);
            }
        }
        if (!inlineTechniquePlacement.m_trailing.empty()) {
            pendingVoiceTechniqueTokens.insert(pendingVoiceTechniqueTokens.end(),
                inlineTechniquePlacement.m_trailing.begin(), inlineTechniquePlacement.m_trailing.end());
        }
        if (tupletOpenedFromEvent && symbolText.find(')') != std::string::npos) {
            closeTupletContext(targetLayer);
        }
    }
    flushPendingQuarterRests();
    flushPendingBeam();
    auto metconCapacityForMeasure = [&](int measureNo) -> double {
        const auto meterIt = meterDirectiveByMeasure.find(measureNo);
        if (meterIt != meterDirectiveByMeasure.end() && meterIt->second.first > 0 && meterIt->second.second > 0) {
            return static_cast<double>(meterIt->second.first) * (4.0 / static_cast<double>(meterIt->second.second));
        }
        return metconCapacityQuarter;
    };
    for (int measureNo = 1; measureNo <= maxMeasure; ++measureNo) {
        const double capacity = metconCapacityForMeasure(measureNo);
        if (!(capacity > 0.0)) {
            continue;
        }
        const double sumQuarter
            = measureProgressQuarterByNo.contains(measureNo) ? measureProgressQuarterByNo.at(measureNo) : 0.0;
        if (sumQuarter + 1.0e-6 < capacity) {
            measures.at(static_cast<size_t>(measureNo - 1))->SetMetcon(BOOLEAN_false);
        }
    }
    if (!endingLabels.empty()) {
        std::sort(endingLabels.begin(), endingLabels.end(),
            [](const EndingLabelPoint &lhs, const EndingLabelPoint &rhs) {
                if (lhs.m_measure != rhs.m_measure) {
                    return lhs.m_measure < rhs.m_measure;
                }
                return lhs.m_order < rhs.m_order;
            });
        int repeatEndMeasure = repeatEndMeasureFromEvents;
        if (repeatEndMeasure <= 0) {
            for (int measureNo = 1; measureNo <= maxMeasure; ++measureNo) {
                const data_BARRENDITION right = rightBarlines.at(static_cast<size_t>(measureNo));
                if (right == BARRENDITION_rptend || right == BARRENDITION_rptboth) {
                    repeatEndMeasure = measureNo;
                }
            }
        }
        for (size_t i = 0; i < endingLabels.size(); ++i) {
            const int startMeasure = std::max(1, endingLabels.at(i).m_measure);
            int endMeasure = maxMeasure;
            if (i + 1 < endingLabels.size()) {
                endMeasure = std::min(maxMeasure, endingLabels.at(i + 1).m_measure - 1);
            }
            else if (repeatEndMeasure > 0 && startMeasure <= repeatEndMeasure) {
                endMeasure = std::min(maxMeasure, repeatEndMeasure);
            }
            if (endMeasure < startMeasure) {
                continue;
            }
            EndingRange range;
            range.m_startMeasure = startMeasure;
            range.m_endMeasure = endMeasure;
            range.m_number = endingLabels.at(i).m_number;
            endingRanges.push_back(range);
        }
    }

    if (!endingRanges.empty()) {
        int lastWrappedMeasure = 0;
        int endingOrdinal = 1;
        for (const EndingRange &range : endingRanges) {
            const int startMeasure = std::max(1, range.m_startMeasure);
            int endMeasure = std::min(maxMeasure, range.m_endMeasure);
            if (startMeasure > endMeasure || startMeasure <= lastWrappedMeasure) {
                continue;
            }
            Ending *ending = new Ending();
            const std::string endingNumber = !range.m_number.empty() ? range.m_number : std::to_string(endingOrdinal);
            ending->SetN(endingNumber);
            section->InsertBefore(measures.at(static_cast<size_t>(startMeasure - 1)), ending);
            for (int measureNo = startMeasure; measureNo <= endMeasure; ++measureNo) {
                section->DetachChild(measures.at(static_cast<size_t>(measureNo - 1))->GetIdx());
                ending->AddChild(measures.at(static_cast<size_t>(measureNo - 1)));
            }
            lastWrappedMeasure = endMeasure;
            ++endingOrdinal;
        }
    }
    {
        int fallbackEndingOrdinal = 1;
        for (Object *child : section->GetChildrenForModification()) {
            if (!child || !child->Is(ENDING)) {
                continue;
            }
            Ending *ending = vrv_cast<Ending *>(child);
            if (!ending->HasN()) {
                ending->SetN(std::to_string(fallbackEndingOrdinal));
            }
            ++fallbackEndingOrdinal;
        }
    }
    struct ExpansionUnit {
        std::string m_refId;
        int m_startMeasure = 0;
        int m_endMeasure = 0;
        bool m_isEnding = false;
        std::vector<int> m_endingPasses;
    };
    std::vector<ExpansionUnit> expansionUnits;
    {
        const auto parseEndingPasses = [&](const std::string &n) -> std::vector<int> {
            std::vector<int> passes;
            std::string token;
            for (const char ch : n) {
                if (ch >= '0' && ch <= '9') {
                    token.push_back(ch);
                }
                else if (!token.empty()) {
                    int value = 0;
                    if (ParseIntStrict(token, value) && value > 0) {
                        passes.push_back(value);
                    }
                    token.clear();
                }
            }
            if (!token.empty()) {
                int value = 0;
                if (ParseIntStrict(token, value) && value > 0) {
                    passes.push_back(value);
                }
            }
            return passes;
        };
        std::unordered_map<std::string, int> measureNoById;
        for (int measureNo = 1; measureNo <= maxMeasure; ++measureNo) {
            measureNoById.emplace(measures.at(static_cast<size_t>(measureNo - 1))->GetID(), measureNo);
        }
        ArrayOfObjects topLevelChildren = section->GetChildrenForModification();
        Section *pendingNonEndingSection = nullptr;
        ExpansionUnit pendingNonEndingUnit;
        auto flushPendingNonEnding = [&]() {
            if (pendingNonEndingSection && pendingNonEndingUnit.m_startMeasure > 0
                && pendingNonEndingUnit.m_endMeasure >= pendingNonEndingUnit.m_startMeasure) {
                pendingNonEndingUnit.m_refId = "#" + pendingNonEndingSection->GetID();
                expansionUnits.push_back(pendingNonEndingUnit);
            }
            pendingNonEndingSection = nullptr;
            pendingNonEndingUnit = ExpansionUnit{};
        };
        for (Object *child : topLevelChildren) {
            if (!child || (!child->Is(MEASURE) && !child->Is(ENDING))) {
                continue;
            }
            if (child->Is(MEASURE)) {
                Measure *measure = vrv_cast<Measure *>(child);
                auto it = measureNoById.find(measure->GetID());
                if (it == measureNoById.end()) {
                    continue;
                }
                const int measureNo = it->second;
                if (!pendingNonEndingSection) {
                    pendingNonEndingSection = new Section();
                    section->InsertBefore(child, pendingNonEndingSection);
                    pendingNonEndingUnit = ExpansionUnit{};
                    pendingNonEndingUnit.m_isEnding = false;
                    pendingNonEndingUnit.m_startMeasure = measureNo;
                    pendingNonEndingUnit.m_endMeasure = measureNo;
                }
                section->DetachChild(child->GetIdx());
                pendingNonEndingSection->AddChild(child);
                pendingNonEndingUnit.m_startMeasure = std::min(pendingNonEndingUnit.m_startMeasure, measureNo);
                pendingNonEndingUnit.m_endMeasure = std::max(pendingNonEndingUnit.m_endMeasure, measureNo);

                bool splitAfterMeasure = false;
                const data_BARRENDITION right = rightBarlines.at(static_cast<size_t>(measureNo));
                if (right == BARRENDITION_rptend || right == BARRENDITION_rptboth) {
                    splitAfterMeasure = true;
                }
                if (measureNo < maxMeasure) {
                    const data_BARRENDITION nextLeft = leftBarlines.at(static_cast<size_t>(measureNo + 1));
                    if (nextLeft == BARRENDITION_rptstart || nextLeft == BARRENDITION_rptboth) {
                        splitAfterMeasure = true;
                    }
                }
                if (splitAfterMeasure) {
                    flushPendingNonEnding();
                }
            }
            else {
                flushPendingNonEnding();
                ExpansionUnit unit;
                unit.m_isEnding = true;
                Ending *ending = vrv_cast<Ending *>(child);
                unit.m_refId = "#" + ending->GetID();
                unit.m_endingPasses = parseEndingPasses(ending->GetN());
                ArrayOfObjects endingChildren = ending->GetChildrenForModification();
                for (Object *endingChild : endingChildren) {
                    if (!endingChild || !endingChild->Is(MEASURE)) {
                        continue;
                    }
                    Measure *endingMeasure = vrv_cast<Measure *>(endingChild);
                    auto it = measureNoById.find(endingMeasure->GetID());
                    if (it == measureNoById.end()) {
                        continue;
                    }
                    if (unit.m_startMeasure == 0 || it->second < unit.m_startMeasure) {
                        unit.m_startMeasure = it->second;
                    }
                    if (it->second > unit.m_endMeasure) {
                        unit.m_endMeasure = it->second;
                    }
                }
                if (unit.m_startMeasure > 0 && unit.m_endMeasure >= unit.m_startMeasure) {
                    expansionUnits.push_back(unit);
                }
            }
        }
        flushPendingNonEnding();
    }
    bool hasRepeatBarline = false;
    int repeatStartMeasure = 0;
    int repeatEndMeasure = 0;
    for (int measureNo = 1; measureNo <= maxMeasure; ++measureNo) {
        const data_BARRENDITION leftBarline = leftBarlines.at(static_cast<size_t>(measureNo));
        const data_BARRENDITION rightBarline = rightBarlines.at(static_cast<size_t>(measureNo));
        if (leftBarline == BARRENDITION_rptstart || leftBarline == BARRENDITION_rptboth) {
            hasRepeatBarline = true;
            if (repeatStartMeasure == 0) {
                repeatStartMeasure = measureNo;
            }
        }
        if (rightBarline == BARRENDITION_rptend || rightBarline == BARRENDITION_rptboth) {
            hasRepeatBarline = true;
            repeatEndMeasure = measureNo;
        }
    }
    if (!expansionUnits.empty()) {
        Expansion *expansion = new Expansion();
        section->InsertChild(expansion, 0);
        if (!hasRepeatBarline || repeatEndMeasure <= 0) {
            for (const ExpansionUnit &unit : expansionUnits) {
                expansion->GetPlistInterface()->AddRefAllowDuplicate(unit.m_refId);
            }
        }
        else {
            if (repeatStartMeasure <= 0) {
                repeatStartMeasure = 1;
            }
            for (const ExpansionUnit &unit : expansionUnits) {
                if (unit.m_endMeasure < repeatStartMeasure) {
                    expansion->GetPlistInterface()->AddRefAllowDuplicate(unit.m_refId);
                }
            }
            std::vector<const ExpansionUnit *> repeatBody;
            std::vector<const ExpansionUnit *> endingUnits;
            for (const ExpansionUnit &unit : expansionUnits) {
                if (unit.m_startMeasure < repeatStartMeasure) {
                    continue;
                }
                if (unit.m_isEnding) {
                    endingUnits.push_back(&unit);
                }
                else if (unit.m_endMeasure <= repeatEndMeasure) {
                    repeatBody.push_back(&unit);
                }
            }
            int maxEndingPass = 0;
            for (const ExpansionUnit *unit : endingUnits) {
                for (const int pass : unit->m_endingPasses) {
                    maxEndingPass = std::max(maxEndingPass, pass);
                }
            }
            const int repeatPasses = std::max(2, maxEndingPass);
            for (int pass = 1; pass <= repeatPasses; ++pass) {
                for (const ExpansionUnit *unit : repeatBody) {
                    expansion->GetPlistInterface()->AddRefAllowDuplicate(unit->m_refId);
                }
                bool passMatchedEnding = false;
                for (const ExpansionUnit *unit : endingUnits) {
                    if (unit->m_endingPasses.empty()) {
                        continue;
                    }
                    if (std::find(unit->m_endingPasses.begin(), unit->m_endingPasses.end(), pass)
                        != unit->m_endingPasses.end()) {
                        expansion->GetPlistInterface()->AddRefAllowDuplicate(unit->m_refId);
                        passMatchedEnding = true;
                    }
                }
                if (!passMatchedEnding) {
                    for (const ExpansionUnit *unit : endingUnits) {
                        if (unit->m_startMeasure > repeatEndMeasure) {
                            expansion->GetPlistInterface()->AddRefAllowDuplicate(unit->m_refId);
                            break;
                        }
                    }
                }
            }
            for (const ExpansionUnit &unit : expansionUnits) {
                if (unit.m_startMeasure > repeatEndMeasure && !unit.m_isEnding) {
                    expansion->GetPlistInterface()->AddRefAllowDuplicate(unit.m_refId);
                }
            }
        }
    }

    // 空小节兜底：填充全音符休止，避免导出后出现空层。
    for (auto &measureLayers : layersByMeasure) {
        for (Layer *layer : measureLayers) {
            if (!layer->GetFirst()) {
                Rest *rest = new Rest();
                rest->SetDur(DURATION_1);
                layer->AddChild(rest);
            }
        }
    }

    StaffGrp *staffGrp = new StaffGrp();
    const auto keyMeterIter = m_parsedDocument.m_titles.find("KeyAndMeters");
    for (int staffNo = 1; staffNo <= maxStaff; ++staffNo) {
        StaffDef *staffDef = new StaffDef();
        staffDef->SetN(staffNo);
        staffDef->SetPpq(kJpwabcPpq);
        staffDef->SetLines(5);
        if (keyMeterIter != m_parsedDocument.m_titles.end()) {
            int keyFifths = 0;
            int meterCount = 0;
            int meterUnit = 0;
            if (ParseKeyAndMetersTitle(keyMeterIter->second.m_text, keyFifths, meterCount, meterUnit)) {
                KeySig *keySig = new KeySig();
                keySig->IsAttribute(false);
                if (keyFifths > 0) {
                    keySig->SetSig({ keyFifths, ACCIDENTAL_WRITTEN_s });
                }
                else if (keyFifths < 0) {
                    keySig->SetSig({ -keyFifths, ACCIDENTAL_WRITTEN_f });
                }
                else {
                    keySig->SetSig({ 0, ACCIDENTAL_WRITTEN_n });
                }
                staffDef->AddChild(keySig);

                if (meterCount > 0 && meterUnit > 0) {
                    MeterSig *meterSig = new MeterSig();
                    meterSig->IsAttribute(false);
                    meterSig->SetCount({ { meterCount }, MeterCountSign::None });
                    meterSig->SetUnit(meterUnit);
                    staffDef->AddChild(meterSig);
                }
            }
        }
        Clef *clef = new Clef();
        clef->IsAttribute(false);
        clef->SetLine(2);
        clef->SetShape(CLEFSHAPE_G);
        staffDef->AddChild(clef);
        staffGrp->AddChild(staffDef);
    }
    m_doc->GetFirstScoreDef()->AddChild(staffGrp);
    PgHead *pgHead = new PgHead();
    pgHead->SetFunc(PGFUNC_first);
    auto appendPgHeadTitle = [&](const std::string &type, const std::string &value, data_HORIZONTALALIGNMENT halign) {
        if (value.empty()) {
            return;
        }
        Rend *rend = new Rend();
        rend->SetHalign(halign);
        rend->SetValign(VERTICALALIGNMENT_middle);
        if (!type.empty()) {
            rend->SetLabel(type);
        }
        Text *text = new Text();
        text->SetText(UTF8to32(value));
        rend->AddChild(text);
        pgHead->AddChild(rend);
    };
    if (m_parsedDocument.m_titles.contains("Title")) {
        appendPgHeadTitle("title", m_parsedDocument.m_titles.at("Title").m_text, HORIZONTALALIGNMENT_center);
    }
    if (m_parsedDocument.m_titles.contains("SubTitle")) {
        appendPgHeadTitle("subtitle", m_parsedDocument.m_titles.at("SubTitle").m_text, HORIZONTALALIGNMENT_center);
    }
    if (m_parsedDocument.m_titles.contains("SubTitle2")) {
        appendPgHeadTitle("subtitle2", m_parsedDocument.m_titles.at("SubTitle2").m_text, HORIZONTALALIGNMENT_center);
    }
    if (m_parsedDocument.m_titles.contains("Intro")) {
        appendPgHeadTitle("intro", m_parsedDocument.m_titles.at("Intro").m_text, HORIZONTALALIGNMENT_center);
    }
    if (m_parsedDocument.m_titles.contains("WordsByAndMusicBy")) {
        appendPgHeadTitle("WordsByAndMusicBy", m_parsedDocument.m_titles.at("WordsByAndMusicBy").m_text,
            HORIZONTALALIGNMENT_right);
    }
    if (pgHead->GetFirst()) {
        m_doc->GetFirstScoreDef()->AddChild(pgHead);
    }
    else {
        delete pgHead;
    }

    // 把 JPWABC 特有信息写入 meiHead/projectDesc，便于溯源与诊断。
    const bool writeProjectDesc = false;
    auto appendProjectDescLine = [&](const std::string &type, const std::string &text) {
        if (!writeProjectDesc) {
            return;
        }
        if (text.empty()) {
            return;
        }
        pugi::xml_node projectDesc = m_doc->m_header.select_node("//meiHead/encodingDesc/projectDesc").node();
        if (!projectDesc) {
            pugi::xml_node meiHead = m_doc->m_header.select_node("//meiHead").node();
            if (!meiHead) {
                return;
            }
            pugi::xml_node encodingDesc = meiHead.child("encodingDesc");
            if (!encodingDesc) {
                encodingDesc = meiHead.append_child("encodingDesc");
            }
            projectDesc = encodingDesc.child("projectDesc");
            if (!projectDesc) {
                projectDesc = encodingDesc.append_child("projectDesc");
            }
        }
        pugi::xml_node p = projectDesc.append_child("p");
        p.append_attribute("type") = type.c_str();
        p.text().set(text.c_str());
    };

    pugi::xml_node titleStmt = m_doc->m_header.select_node("//meiHead/fileDesc/titleStmt").node();
    if (titleStmt) {
        auto setPrimaryTitle = [&](const std::string &titleText) {
            if (titleText.empty()) {
                return;
            }
            pugi::xml_node primaryTitle = titleStmt.child("title");
            if (!primaryTitle) {
                primaryTitle = titleStmt.append_child("title");
            }
            primaryTitle.text().set(titleText.c_str());
        };
        if (m_parsedDocument.m_titles.contains("Title")) {
            setPrimaryTitle(m_parsedDocument.m_titles.at("Title").m_text);
        }
    }

    if (m_parsedDocument.m_titles.contains("KeyAndMeters")) {
        appendProjectDescLine("jpwabc-key-and-meters", m_parsedDocument.m_titles.at("KeyAndMeters").m_text);
    }
    for (const auto &[optionName, option] : m_parsedDocument.m_options) {
        if (option.m_values.empty()) {
            continue;
        }
        std::ostringstream optionText;
        optionText << optionName << "=";
        for (size_t i = 0; i < option.m_values.size(); ++i) {
            if (i > 0) {
                optionText << ",";
            }
            optionText << option.m_values.at(i);
        }
        appendProjectDescLine("jpwabc-option", optionText.str());
    }
    appendProjectDescLine("jpwabc-tie-pairs", std::to_string(tiePairCountGenerated));
    appendProjectDescLine("jpwabc-grace-notes", std::to_string(graceNoteCountGenerated));
    appendProjectDescLine("jpwabc-grace-attach-pairs", std::to_string(graceAttachPairCountGenerated));
    appendProjectDescLine("jpwabc-r8-beat-cuts", std::to_string(m_parsedDocument.m_r8BeatCuts));
    appendProjectDescLine("jpwabc-r8-beat-cut-predict", std::to_string(m_parsedDocument.m_r8BeatCutPredict));
    appendProjectDescLine("jpwabc-r8-dotted", std::to_string(m_parsedDocument.m_r8Dotted));
    appendProjectDescLine(
        "jpwabc-r8-cut-suppressed-tuplet", std::to_string(m_parsedDocument.m_r8BeatCutSuppressedTuplet));
    appendProjectDescLine("jpwabc-r8-cut-suppressed-tie", std::to_string(m_parsedDocument.m_r8BeatCutSuppressedTie));
    for (const auto &[usage, font] : m_parsedDocument.m_fonts) {
        std::ostringstream fontText;
        fontText << usage << "=" << font.m_family << "," << std::fixed << std::setprecision(2) << font.m_size << ","
                 << (font.m_bold ? "1" : "0") << "," << (font.m_italic ? "1" : "0") << ","
                 << (font.m_underline ? "1" : "0");
        appendProjectDescLine("jpwabc-font", fontText.str());
    }
    bool verboseWordsMapLog = false;
    if (const char *env = std::getenv("JPWABC_WORDS_MAP_LOG")) {
        std::string normalized(env);
        std::transform(normalized.begin(), normalized.end(), normalized.begin(),
            [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        verboseWordsMapLog = normalized == "1" || normalized == "true" || normalized == "yes" || normalized == "on";
    }
    for (const auto &wordsBlock : m_parsedDocument.m_wordsBlocks) {
        std::ostringstream wordsText;
        wordsText << "W" << wordsBlock.m_verseIndex;
        if (wordsBlock.m_hasVerseRange) {
            wordsText << "-" << wordsBlock.m_verseEndIndex;
        }
        wordsText << "@" << wordsBlock.m_startMeasure << "," << wordsBlock.m_startNote << ":";
        for (size_t i = 0; i < wordsBlock.m_lyricLines.size(); ++i) {
            if (i > 0) {
                wordsText << " | ";
            }
            wordsText << wordsBlock.m_lyricLines.at(i);
        }
        appendProjectDescLine("jpwabc-words", wordsText.str());

        if (wordsBlock.m_startMeasure <= 0
            || wordsBlock.m_startMeasure >= static_cast<int>(firstLyricSymbolIndexByMeasure.size())) {
            continue;
        }
        const int startMeasureSymbolIndex
            = firstLyricSymbolIndexByMeasure.at(static_cast<size_t>(wordsBlock.m_startMeasure));
        if (startMeasureSymbolIndex < 0) {
            continue;
        }
        const int startIndex = startMeasureSymbolIndex + std::max(1, wordsBlock.m_startNote) - 1;
        if (startIndex < 0 || startIndex >= static_cast<int>(lyricSymbolAnchors.size())) {
            continue;
        }
        const int verseNumber = (wordsBlock.m_verseIndex > 0) ? wordsBlock.m_verseIndex : 1;
        int cursor = startIndex;
        if (verboseWordsMapLog) {
            LogInfo("JPWABC words map start: verse=%d anchor=%d,%d startIndex=%d", verseNumber, wordsBlock.m_startMeasure,
                wordsBlock.m_startNote, startIndex);
        }
        for (const auto &units : wordsBlock.m_lyricUnits) {
            for (const auto &unit : units) {
                if (IsWordsSkipSymbol(unit)) {
                    if (cursor >= static_cast<int>(lyricSymbolAnchors.size())) {
                        break;
                    }
                    if (verboseWordsMapLog) {
                        LogInfo("JPWABC words map skip: verse=%d unit=/ cursor=%d->%d", verseNumber, cursor, cursor + 1);
                    }
                    ++cursor;
                    continue;
                }
                while (cursor < static_cast<int>(lyricSymbolAnchors.size())
                    && lyricSymbolAnchors.at(static_cast<size_t>(cursor)).m_note == nullptr) {
                    ++cursor;
                }
                if (cursor >= static_cast<int>(lyricSymbolAnchors.size())) {
                    break;
                }
                Note *targetNote = lyricSymbolAnchors.at(static_cast<size_t>(cursor)).m_note;
                if (targetNote) {
                    bool verseAlreadyExists = false;
                    for (Object *child : targetNote->GetChildren()) {
                        if (!child || !child->Is(VERSE)) {
                            continue;
                        }
                        Verse *existingVerse = vrv_cast<Verse *>(child);
                        if (existingVerse && existingVerse->HasN() && existingVerse->GetN() == verseNumber) {
                            verseAlreadyExists = true;
                            break;
                        }
                    }
                    if (verseAlreadyExists) {
                        if (verboseWordsMapLog) {
                            const auto &anchor = lyricSymbolAnchors.at(static_cast<size_t>(cursor));
                            LogInfo("JPWABC words map dup: verse=%d unit=%s cursor=%d measure=%d tstamp=%.3f", verseNumber,
                                unit.c_str(), cursor, anchor.m_measure, anchor.m_tstamp);
                        }
                        ++cursor;
                        continue;
                    }
                    Verse *verse = new Verse();
                    verse->SetN(verseNumber);
                    Syl *syl = new Syl();
                    Text *text = new Text();
                    text->SetText(UTF8to32(unit));
                    syl->AddChild(text);
                    verse->AddChild(syl);
                    targetNote->AddChild(verse);
                    if (verboseWordsMapLog) {
                        const auto &anchor = lyricSymbolAnchors.at(static_cast<size_t>(cursor));
                        LogInfo("JPWABC words map put: verse=%d unit=%s cursor=%d measure=%d tstamp=%.3f", verseNumber,
                            unit.c_str(), cursor, anchor.m_measure, anchor.m_tstamp);
                    }
                }
                ++cursor;
            }
        }
    }
    std::vector<std::vector<int>> symbolIndicesByMeasure(static_cast<size_t>(maxMeasure + 1));
    std::vector<std::vector<int>> lyricAnchorIndicesByMeasure(static_cast<size_t>(maxMeasure + 1));
    std::unordered_map<int, int> lyricAnchorByElementIndex;
    std::unordered_map<int, double> tstampByElementIndex;
    for (const auto &indexed : m_parsedDocument.m_indexedElements) {
        if (!indexed.m_attachable || indexed.m_elementIndex <= 0) {
            continue;
        }
        const int measureNo = indexed.m_measure;
        if (measureNo > 0 && measureNo <= maxMeasure) {
            symbolIndicesByMeasure.at(static_cast<size_t>(measureNo)).push_back(indexed.m_elementIndex);
        }
    }
    for (size_t i = 0; i < lyricSymbolAnchors.size(); ++i) {
        const auto &anchor = lyricSymbolAnchors.at(i);
        if (anchor.m_measure <= 0 || anchor.m_measure > maxMeasure) {
            continue;
        }
        if (!anchor.m_note && !anchor.m_rest) {
            continue;
        }
        lyricAnchorIndicesByMeasure.at(static_cast<size_t>(anchor.m_measure)).push_back(static_cast<int>(i));
    }
    for (size_t i = 1; i < symbolIndicesByMeasure.size(); ++i) {
        auto &symbolBucket = symbolIndicesByMeasure.at(i);
        auto &anchorBucket = lyricAnchorIndicesByMeasure.at(i);
        std::sort(symbolBucket.begin(), symbolBucket.end());
        symbolBucket.erase(std::unique(symbolBucket.begin(), symbolBucket.end()), symbolBucket.end());
        const size_t pairCount = std::min(symbolBucket.size(), anchorBucket.size());
        for (size_t j = 0; j < pairCount; ++j) {
            const int elementIndex = symbolBucket.at(j);
            const int anchorIndex = anchorBucket.at(j);
            lyricAnchorByElementIndex[elementIndex] = anchorIndex;
            tstampByElementIndex[elementIndex]
                = std::max(1.0, lyricSymbolAnchors.at(static_cast<size_t>(anchorIndex)).m_tstamp);
        }
    }
    std::vector<int> attachableElementIndices;
    attachableElementIndices.reserve(lyricAnchorByElementIndex.size());
    for (const auto &entry : lyricAnchorByElementIndex) {
        attachableElementIndices.push_back(entry.first);
    }
    std::sort(attachableElementIndices.begin(), attachableElementIndices.end());

    struct AttachmentAnchorResolution {
        int m_anchorSymbolIndex = -1;
        int m_elementIndex = 0;
        std::string m_source;
    };

    auto resolveAttachmentAnchorSymbolIndex
        = [&](const ParsedDocument::ParsedAttachment &attachment) -> AttachmentAnchorResolution {
        AttachmentAnchorResolution resolution;
        if (attachment.m_globalIndex > 0) {
            const auto elementIt = lyricAnchorByElementIndex.find(attachment.m_globalIndex);
            if (elementIt != lyricAnchorByElementIndex.end()) {
                resolution.m_anchorSymbolIndex = elementIt->second;
                resolution.m_elementIndex = attachment.m_globalIndex;
                resolution.m_source = "global";
                return resolution;
            }
            if (!attachableElementIndices.empty()) {
                const auto lb = std::lower_bound(
                    attachableElementIndices.begin(), attachableElementIndices.end(), attachment.m_globalIndex);
                if (lb != attachableElementIndices.begin()) {
                    const int prevElementIndex = *(lb - 1);
                    const auto prevIt = lyricAnchorByElementIndex.find(prevElementIndex);
                    if (prevIt != lyricAnchorByElementIndex.end()) {
                        resolution.m_anchorSymbolIndex = prevIt->second;
                        resolution.m_elementIndex = prevElementIndex;
                        resolution.m_source = "global-nearest-prev";
                        return resolution;
                    }
                }
                if (lb != attachableElementIndices.end()) {
                    const int nextElementIndex = *lb;
                    const auto nextIt = lyricAnchorByElementIndex.find(nextElementIndex);
                    if (nextIt != lyricAnchorByElementIndex.end()) {
                        resolution.m_anchorSymbolIndex = nextIt->second;
                        resolution.m_elementIndex = nextElementIndex;
                        resolution.m_source = "global-nearest-next";
                        return resolution;
                    }
                }
            }
        }
        if (attachment.m_measure > 0 && attachment.m_measure <= maxMeasure && attachment.m_note > 0) {
            const auto &bucket = symbolIndicesByMeasure.at(static_cast<size_t>(attachment.m_measure));
            const int local = attachment.m_note - 1;
            if (local >= 0 && local < static_cast<int>(bucket.size())) {
                const int elementIndex = bucket.at(static_cast<size_t>(local));
                const auto elementIt = lyricAnchorByElementIndex.find(elementIndex);
                if (elementIt != lyricAnchorByElementIndex.end()) {
                    resolution.m_anchorSymbolIndex = elementIt->second;
                    resolution.m_elementIndex = elementIndex;
                    resolution.m_source = "measure-note";
                    return resolution;
                }
            }
        }
        resolution.m_source = "none";
        return resolution;
    };

    bool verboseAttachmentAnchorLog = false;
    if (const char *env = std::getenv("JPWABC_ATTACHMENT_ANCHOR_LOG")) {
        std::string normalized(env);
        std::transform(normalized.begin(), normalized.end(), normalized.begin(),
            [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        verboseAttachmentAnchorLog = normalized == "1" || normalized == "true" || normalized == "yes" || normalized == "on";
    }

    auto buildAttachmentRenderTarget = [&](const auto &attachment) -> AttachmentRenderTarget {
        AttachmentRenderTarget target;
        if (attachment.m_type == "Text") {
            target.m_dirText = (attachment.m_values.size() >= 2) ? attachment.m_values.at(1) : attachment.m_type;
            return target;
        }
        if (attachment.m_type == "Extend" && !attachment.m_values.empty()) {
            const std::string &token = attachment.m_values.at(0);
            if (token == "{\\xF1C3}" || token == "{\\xF508}") {
                target.m_dirText = "T";
                return target;
            }
            if (token == "{\\xF1D7}") {
                target.m_dirText = "h";
                return target;
            }
            if (token == "{\\xF5F9}") {
                target.m_dirText = "/颤音";
                return target;
            }
            if (token == "{\\xF342}") {
                target.m_dirText = "/前弯音";
                return target;
            }
            target.m_dirText = DecodeAttachmentUnicodeToken(token);
            return target;
        }
        if (!attachment.m_values.empty()) {
            target.m_dirText = attachment.m_values.at(0);
            return target;
        }
        target.m_dirText = attachment.m_type;
        return target;
    };
    auto isIgnoredTextControlPayload = [](const std::string &payload) {
        size_t begin = 0;
        while (begin < payload.size() && std::isspace(static_cast<unsigned char>(payload.at(begin)))) {
            ++begin;
        }
        size_t end = payload.size();
        while (end > begin && std::isspace(static_cast<unsigned char>(payload.at(end - 1)))) {
            --end;
        }
        const std::string trimmed = payload.substr(begin, end - begin);
        std::string normalized;
        normalized.reserve(trimmed.size());
        for (const unsigned char ch : trimmed) {
            normalized.push_back(static_cast<char>(std::tolower(ch)));
        }
        return normalized.rfind("{cpo:", 0) == 0 || normalized.rfind("{cp0:", 0) == 0
            || normalized.rfind("{cnn:", 0) == 0 || normalized.rfind("{hpf:", 0) == 0;
    };

    for (size_t attachmentIndex = 0; attachmentIndex < m_parsedDocument.m_attachments.size(); ++attachmentIndex) {
        const auto &attachment = m_parsedDocument.m_attachments.at(attachmentIndex);
        if (attachment.m_offsetY < -2.7) {
            continue;
        }
        std::ostringstream attachmentText;
        attachmentText << attachment.m_type << "@" << attachment.m_anchorToken << "(" << attachment.m_offsetX << ","
                       << attachment.m_offsetY << ")=";
        for (size_t i = 0; i < attachment.m_values.size(); ++i) {
            if (i > 0) {
                attachmentText << ",";
            }
            attachmentText << attachment.m_values.at(i);
        }
        appendProjectDescLine("jpwabc-attachment", attachmentText.str());

        AttachmentAnchorResolution anchorResolution;
        if (attachmentIndex < m_parsedDocument.m_attachmentBindings.size()) {
            const auto &binding = m_parsedDocument.m_attachmentBindings.at(attachmentIndex);
            if (binding.m_resolved && binding.m_resolvedElementIndex > 0) {
                anchorResolution.m_elementIndex = binding.m_resolvedElementIndex;
                anchorResolution.m_source = binding.m_source;
                const auto anchorIt = lyricAnchorByElementIndex.find(binding.m_resolvedElementIndex);
                if (anchorIt != lyricAnchorByElementIndex.end()) {
                    anchorResolution.m_anchorSymbolIndex = anchorIt->second;
                }
                else {
                    anchorResolution.m_source += "-no-lyric-anchor";
                }
            }
            else {
                anchorResolution.m_source = binding.m_source;
            }
        }
        const bool isBarlineAnchorSource = (anchorResolution.m_source.rfind("barline", 0) == 0);
        if (anchorResolution.m_source.empty()
            || (anchorResolution.m_anchorSymbolIndex < 0 && !isBarlineAnchorSource)) {
            anchorResolution = resolveAttachmentAnchorSymbolIndex(attachment);
        }
        const int anchorSymbolIndex = anchorResolution.m_anchorSymbolIndex;
        int ownerMeasure = 1;
        if (anchorSymbolIndex >= 0) {
            ownerMeasure = lyricSymbolAnchors.at(static_cast<size_t>(anchorSymbolIndex)).m_measure;
        }
        else if (attachment.m_measure > 0) {
            ownerMeasure = attachment.m_measure;
        }
        else if (attachment.m_barlineMeasure > 0) {
            ownerMeasure = attachment.m_barlineMeasure;
        }
        ownerMeasure = std::clamp(ownerMeasure, 1, maxMeasure);

        if (attachment.m_type == "Text" && attachment.m_values.size() >= 2) {
            if (isIgnoredTextControlPayload(attachment.m_values.at(1))) {
                LogWarning("JPWABC import: Text Attachments control payload is ignored at line %d", attachment.m_lineNo);
                continue;
            }
            int imsMode = 0;
            double imsWidth = 0.0;
            int imsRepeatCount = 0;
            if (ParseImsTextPayload(attachment.m_values.at(1), imsMode, imsWidth, imsRepeatCount)) {
                Measure *targetMeasure = measures.at(static_cast<size_t>(ownerMeasure - 1));
                Layer *targetLayer = vrv_cast<Layer *>(targetMeasure->FindDescendantByType(LAYER));
                if (targetLayer) {
                    Object *existingMultiRest = targetLayer->FindDescendantByType(MULTIREST, 1);
                    MultiRest *multiRest = vrv_cast<MultiRest *>(existingMultiRest);
                    if (!multiRest) {
                        while (Object *restObj = targetLayer->FindDescendantByType(REST, 1)) {
                            targetLayer->DeleteChild(restObj);
                        }
                        multiRest = new MultiRest();
                        targetLayer->AddChild(multiRest);
                    }
                    if (imsRepeatCount > 0) {
                        multiRest->SetNum(imsRepeatCount);
                    }
                }
                continue;
            }
        }

        const AttachmentRenderTarget renderTarget = buildAttachmentRenderTarget(attachment);
        int anchorOrderInMeasure = -1;
        if (anchorResolution.m_elementIndex > 0 && ownerMeasure > 0 && ownerMeasure <= maxMeasure) {
            const auto &measureIndices = symbolIndicesByMeasure.at(static_cast<size_t>(ownerMeasure));
            const auto it = std::find(measureIndices.begin(), measureIndices.end(), anchorResolution.m_elementIndex);
            if (it != measureIndices.end()) {
                anchorOrderInMeasure = static_cast<int>(std::distance(measureIndices.begin(), it)) + 1;
            }
        }
        if (attachment.m_type == "Brace") {
            const bool isFirstMeasureBrace = (ownerMeasure == 1);
            const bool isEarlyAnchorBrace = (anchorOrderInMeasure > 0 && anchorOrderInMeasure < 3);
            if (isFirstMeasureBrace || isEarlyAnchorBrace) {
                GrpSym *grpSym = new GrpSym();
                const std::string braceType = attachment.m_values.empty() ? "" : attachment.m_values.at(0);
                grpSym->SetSymbol((braceType == "HuaKuoHao") ? staffGroupingSym_SYMBOL_brace
                                                              : staffGroupingSym_SYMBOL_bracket);
                staffGrp->AddChild(grpSym);
            }
            continue;
        }
        double resolvedTstamp = 1.0;
        if (anchorResolution.m_elementIndex > 0) {
            const auto tstampIt = tstampByElementIndex.find(anchorResolution.m_elementIndex);
            if (tstampIt != tstampByElementIndex.end() && tstampIt->second > 0.0) {
                resolvedTstamp = tstampIt->second;
            }
        }
        resolvedTstamp = std::round(resolvedTstamp * 100.0) / 100.0;
        std::string resolvedStartId;
        Note *resolvedAnchorNote = nullptr;
        Rest *resolvedAnchorRest = nullptr;
        auto resolveAnchorTstampFromPointer = [&](Note *notePtr, Rest *restPtr) -> double {
            for (const auto &anchor : lyricSymbolAnchors) {
                if (notePtr && anchor.m_note == notePtr) {
                    return std::max(1.0, anchor.m_tstamp);
                }
                if (restPtr && anchor.m_rest == restPtr) {
                    return std::max(1.0, anchor.m_tstamp);
                }
            }
            return 0.0;
        };
        if (anchorSymbolIndex >= 0) {
            resolvedAnchorNote = lyricSymbolAnchors.at(static_cast<size_t>(anchorSymbolIndex)).m_note;
            resolvedAnchorRest = lyricSymbolAnchors.at(static_cast<size_t>(anchorSymbolIndex)).m_rest;
            if (resolvedAnchorNote && !resolvedAnchorNote->GetID().empty()
                && resolvedAnchorNote->GetID().rfind("jpwabc-note-", 0) == 0) {
                resolvedStartId = "#" + resolvedAnchorNote->GetID();
            }
            else if (resolvedAnchorRest && !resolvedAnchorRest->GetID().empty()
                && resolvedAnchorRest->GetID().rfind("jpwabc-rest-", 0) == 0) {
                resolvedStartId = "#" + resolvedAnchorRest->GetID();
            }
        }
        if (resolvedStartId.empty() && attachment.m_measure > 0 && attachment.m_note > 0 && ownerMeasure > 0
            && ownerMeasure <= maxMeasure) {
            Measure *owner = measures.at(static_cast<size_t>(ownerMeasure - 1));
            Layer *ownerLayer = vrv_cast<Layer *>(owner->FindDescendantByType(LAYER));
            if (ownerLayer) {
                auto durationQuarterFromChild = [&](Object *child) -> double {
                    if (!child) {
                        return 0.0;
                    }
                    if (child->GetClassId() == NOTE) {
                        if (Note *note = vrv_cast<Note *>(child)) {
                            return static_cast<double>(note->GetDurPpq()) / static_cast<double>(kJpwabcPpq);
                        }
                    }
                    else if (child->GetClassId() == REST) {
                        if (Rest *rest = vrv_cast<Rest *>(child)) {
                            return static_cast<double>(rest->GetDurPpq()) / static_cast<double>(kJpwabcPpq);
                        }
                    }
                    else if (child->GetClassId() == CHORD) {
                        if (Chord *chord = vrv_cast<Chord *>(child)) {
                            return static_cast<double>(chord->GetDurPpq()) / static_cast<double>(kJpwabcPpq);
                        }
                    }
                    return 0.0;
                };
                int elementOrdinal = 0;
                double ordinalQuarterOffset = 0.0;
                double ordinalResolvedTstamp = 0.0;
                const auto &layerChildren = ownerLayer->GetChildren();
                for (Object *child : layerChildren) {
                    if (!child) {
                        continue;
                    }
                    if (child->GetClassId() == NOTE) {
                        ++elementOrdinal;
                        if (elementOrdinal == attachment.m_note) {
                            resolvedAnchorNote = vrv_cast<Note *>(child);
                            ordinalResolvedTstamp = quarterOffsetToTstamp(ordinalQuarterOffset);
                            break;
                        }
                        ordinalQuarterOffset += std::max(0.0, durationQuarterFromChild(child));
                    }
                    else if (child->GetClassId() == REST) {
                        ++elementOrdinal;
                        if (elementOrdinal == attachment.m_note) {
                            resolvedAnchorRest = vrv_cast<Rest *>(child);
                            ordinalResolvedTstamp = quarterOffsetToTstamp(ordinalQuarterOffset);
                            break;
                        }
                        ordinalQuarterOffset += std::max(0.0, durationQuarterFromChild(child));
                    }
                    else if (child->GetClassId() == CHORD) {
                        ++elementOrdinal;
                        if (elementOrdinal == attachment.m_note) {
                            Note *chordAnchor = vrv_cast<Note *>(child->FindDescendantByType(NOTE, 1));
                            if (chordAnchor) {
                                resolvedAnchorNote = chordAnchor;
                            }
                            ordinalResolvedTstamp = quarterOffsetToTstamp(ordinalQuarterOffset);
                            break;
                        }
                        ordinalQuarterOffset += std::max(0.0, durationQuarterFromChild(child));
                    }
                }
                if (resolvedAnchorNote && !resolvedAnchorNote->GetID().empty()) {
                    resolvedStartId = "#" + resolvedAnchorNote->GetID();
                }
                else if (resolvedAnchorRest && !resolvedAnchorRest->GetID().empty()) {
                    resolvedStartId = "#" + resolvedAnchorRest->GetID();
                }
                if (ordinalResolvedTstamp > 0.0) {
                    resolvedTstamp = std::round(ordinalResolvedTstamp * 100.0) / 100.0;
                }
                else {
                    const double fallbackTstamp = resolveAnchorTstampFromPointer(resolvedAnchorNote, resolvedAnchorRest);
                    if (fallbackTstamp > 0.0) {
                        resolvedTstamp = std::round(fallbackTstamp * 100.0) / 100.0;
                    }
                }
            }
        }
        if (verboseAttachmentAnchorLog) {
            std::ostringstream msg;
            msg << "Attachment anchor line=" << attachment.m_lineNo << ",type=" << attachment.m_type
                << ",token=" << attachment.m_anchorToken << ",globalIndex=" << attachment.m_globalIndex
                << ",measure=" << attachment.m_measure << ",note=" << attachment.m_note << ",source="
                << anchorResolution.m_source << ",resolvedElementIndex=" << anchorResolution.m_elementIndex
                << ",anchorSymbolIndex=" << anchorSymbolIndex << ",tstamp=" << std::fixed << std::setprecision(2)
                << resolvedTstamp << ",startid=" << (resolvedStartId.empty() ? "-" : resolvedStartId);
            LogDiagnosticInfo(m_parsedDocument, "JPWABC_I4201", msg.str(), attachment.m_lineNo, 0);
        }

        auto appendAttachmentDir = [&](const std::string &textValue) {
            Dir *dir = new Dir();
            dir->SetType("jpwabc-attachment");
            dir->SetStaff(dir->AttStaffIdent::StrToXsdPositiveIntegerList("1"));
            dir->SetPlace((attachment.m_offsetY <= 0.0) ? STAFFREL_above : STAFFREL_below);
            dir->SetTstamp(resolvedTstamp);
            Rend *dirRend = new Rend();
            Text *text = new Text();
            text->SetText(UTF8to32(textValue));
            dirRend->AddChild(text);
            dir->AddChild(dirRend);
            measures.at(static_cast<size_t>(ownerMeasure - 1))->AddChild(dir);
        };

        if (attachment.m_type == "Often" && !attachment.m_values.empty()) {
            const std::string &token = attachment.m_values.at(0);
            if (token == "HuanQi") {
                appendAttachmentDir("V");
                continue;
            }
            if (token == "Repeat-DC") {
                appendAttachmentDir("D.C.");
                continue;
            }
            if (token == "Repeat-DS") {
                appendAttachmentDir("D.S.");
                continue;
            }
            if (token == "Repeat-Fine") {
                appendAttachmentDir("Fine.");
                continue;
            }
            if (token == "Repeat-Coda") {
                appendAttachmentDir("Coda.");
                continue;
            }
            if (token == "Repeat-Segno") {
                appendAttachmentDir("Segno.");
                continue;
            }
            if (token == "BoYin" || token == "BoYin-down") {
                if (!resolvedStartId.empty()) {
                    Mordent *mordent = new Mordent();
                    mordent->SetStartid(resolvedStartId);
                    mordent->SetForm((token == "BoYin") ? mordentLog_FORM_upper : mordentLog_FORM_lower);
                    measures.at(static_cast<size_t>(ownerMeasure - 1))->AddChild(mordent);
                }
                continue;
            }
            if (token == "ChanYin") {
                if (!resolvedStartId.empty()) {
                    Trill *trill = new Trill();
                    trill->SetStartid(resolvedStartId);
                    measures.at(static_cast<size_t>(ownerMeasure - 1))->AddChild(trill);
                }
                continue;
            }
            if (token == "ZhongYin" || token == "DunYin" || token == "BaoChiYin" || token == "RenYiYanChang") {
                if (resolvedAnchorNote) {
                    Artic *artic = new Artic();
                    if (token == "ZhongYin") {
                        artic->SetArtic({ ARTICULATION_acc });
                    }
                    else if (token == "DunYin") {
                        artic->SetArtic({ ARTICULATION_stacciss });
                    }
                    else {
                        artic->SetArtic({ ARTICULATION_ten });
                    }
                    resolvedAnchorNote->AddChild(artic);
                }
                continue;
            }
            if (token == "Force-p" || token == "Force-mp" || token == "Force-mf" || token == "Force-f"
                || token == "Force-ppp" || token == "Force-pp" || token == "Force-ff" || token == "Force-fff") {
                static const std::unordered_map<std::string, std::string> kForceToDynam = { { "Force-p", "p" },
                    { "Force-mp", "mp" }, { "Force-mf", "mf" }, { "Force-f", "f" }, { "Force-ppp", "ppp" },
                    { "Force-pp", "pp" }, { "Force-ff", "ff" }, { "Force-fff", "fff" } };
                const auto dynamIt = kForceToDynam.find(token);
                if (dynamIt != kForceToDynam.end()) {
                    Dynam *dynam = new Dynam();
                    dynam->SetStaff(dynam->AttStaffIdent::StrToXsdPositiveIntegerList("1"));
                    dynam->SetPlace((attachment.m_offsetY <= 0.0) ? STAFFREL_above : STAFFREL_below);
                    dynam->SetTstamp(resolvedTstamp);
                    Text *text = new Text();
                    text->SetText(UTF8to32(dynamIt->second));
                    dynam->AddChild(text);
                    measures.at(static_cast<size_t>(ownerMeasure - 1))->AddChild(dynam);
                }
                else {
                    appendAttachmentDir(token);
                }
                continue;
            }
        }
        appendAttachmentDir(renderTarget.m_dirText);
    }
    for (const auto &pageSymbol : m_parsedDocument.m_pageSymbols) {
        std::ostringstream pageText;
        pageText << pageSymbol.m_type << "@" << pageSymbol.m_pageIndex << "," << pageSymbol.m_pageX << ","
                 << pageSymbol.m_pageY << "=";
        for (size_t i = 0; i < pageSymbol.m_values.size(); ++i) {
            if (i > 0) {
                pageText << ",";
            }
            pageText << pageSymbol.m_values.at(i);
        }
        appendProjectDescLine("jpwabc-page", pageText.str());
    }
    for (const auto &overlay : m_parsedDocument.m_overlaySegments) {
        std::ostringstream overlayText;
        overlayText << overlay.m_type << "#" << overlay.m_typeIndex << "@m" << overlay.m_measure << ",o"
                    << overlay.m_order << ",s" << overlay.m_anchorSymbolIndex << "=" << overlay.m_rawText;
        appendProjectDescLine("jpwabc-overlay", overlayText.str());
    }
    if (!writeProjectDesc) {
        pugi::xml_node projectDesc = m_doc->m_header.select_node("//meiHead/encodingDesc/projectDesc").node();
        if (projectDesc) {
            pugi::xml_node parent = projectDesc.parent();
            if (parent) {
                parent.remove_child(projectDesc);
            }
        }
    }

    if (!meterDirectiveByMeasure.empty()) {
        std::vector<int> insertionMeasures;
        insertionMeasures.reserve(meterDirectiveByMeasure.size());
        for (const auto &entry : meterDirectiveByMeasure) {
            if (entry.first > 0) {
                insertionMeasures.push_back(entry.first);
            }
        }
        std::sort(insertionMeasures.begin(), insertionMeasures.end());
        insertionMeasures.erase(std::unique(insertionMeasures.begin(), insertionMeasures.end()), insertionMeasures.end());
        auto findMeasureByNo = [&](int targetMeasureNo) -> Measure * {
            std::vector<Object *> stack;
            stack.push_back(score);
            while (!stack.empty()) {
                Object *node = stack.back();
                stack.pop_back();
                if (node->Is(MEASURE)) {
                    Measure *measure = vrv_cast<Measure *>(node);
                    int measureNo = 0;
                    if (measure && ParseIntStrict(measure->GetN(), measureNo) && measureNo == targetMeasureNo) {
                        return measure;
                    }
                }
                for (Object *child : node->GetChildrenForModification()) {
                    stack.push_back(child);
                }
            }
            return nullptr;
        };
        for (int measureNo : insertionMeasures) {
            Measure *targetMeasure = findMeasureByNo(measureNo);
            if (!targetMeasure || !targetMeasure->GetParent()) {
                continue;
            }
            const auto [meterCount, meterUnit] = meterDirectiveByMeasure.at(measureNo);
            ScoreDef *localScoreDef = new ScoreDef();
            MeterSig *meterSig = new MeterSig();
            meterSig->IsAttribute(false);
            meterSig->SetCount({ { meterCount }, MeterCountSign::None });
            meterSig->SetUnit(meterUnit);
            localScoreDef->AddChild(meterSig);
            targetMeasure->GetParent()->InsertBefore(targetMeasure, localScoreDef);
        }
    }
    else {
        m_doc->ConvertToPageBasedDoc();
    }
    {
        int measureNumberOffset = 0;
        for (size_t i = 0; i < measures.size(); ++i) {
            Measure *measure = measures.at(i);
            const int displayMeasureNo = static_cast<int>(i) + 1 + measureNumberOffset;
            measure->SetN(std::to_string(displayMeasureNo));
            int repeatedCount = 1;
            MultiRest *multiRest = vrv_cast<MultiRest *>(measure->FindDescendantByType(MULTIREST));
            if (multiRest && multiRest->HasNum()) {
                repeatedCount = std::max(1, multiRest->GetNum());
            }
            else {
                MRpt *mRpt = vrv_cast<MRpt *>(measure->FindDescendantByType(MRPT));
                if (mRpt && mRpt->HasNum()) {
                    repeatedCount = std::max(1, mRpt->GetNum());
                }
            }
            if (repeatedCount > 1) {
                measureNumberOffset += (repeatedCount - 1);
            }
        }
    }

    return true;
}

/**
 * 基于语义产物的纯映射导出（骨架）：仅创建小节与左右小节线，不进行音符/休止映射。
 */
bool JPWABCInput::BuildDocFromSemanticGraph()
{
    m_doc->Reset();
    m_doc->SetType(Raw);
    m_doc->GenerateMEIHeader();

    Mdiv *mdiv = new Mdiv();
    mdiv->SetVisibility(Visible);
    m_doc->AddChild(mdiv);

    Score *score = new Score();
    mdiv->AddChild(score);

    Section *section = new Section();
    score->AddChild(section);

    int maxMeasure = 0;
    for (const auto &n : m_parsedDocument.m_measureGraph) {
        maxMeasure = std::max(maxMeasure, n.m_measure);
    }
    if (maxMeasure <= 0) {
        for (const auto &ev : m_parsedDocument.m_resolvedEvents) {
            maxMeasure = std::max(maxMeasure, ev.m_measure);
        }
    }
    if (maxMeasure <= 0) {
        maxMeasure = 1;
    }

    std::vector<Measure *> measures;
    measures.reserve(maxMeasure);
    std::vector<Layer *> layers;
    layers.reserve(maxMeasure);
    int meterCountForMetcon = 4;
    int meterUnitForMetcon = 4;
    std::string pitchKeyName = "C";
    int pitchKeyFifths = 0;
    const auto keyMeterIterForMetcon = m_parsedDocument.m_titles.find("KeyAndMeters");
    if (keyMeterIterForMetcon != m_parsedDocument.m_titles.end()) {
        int keyFifths = 0;
        int parsedMeterCount = 0;
        int parsedMeterUnit = 0;
        if (ParseKeyAndMetersTitle(
                keyMeterIterForMetcon->second.m_text, keyFifths, parsedMeterCount, parsedMeterUnit)
            && parsedMeterCount > 0 && parsedMeterUnit > 0) {
            meterCountForMetcon = parsedMeterCount;
            meterUnitForMetcon = parsedMeterUnit;
        }
        std::string parsedKeyName;
        if (ExtractKeyNameFromKeyAndMetersTitle(keyMeterIterForMetcon->second.m_text, parsedKeyName)) {
            pitchKeyName = parsedKeyName;
            ParseKeyNameToFifths(parsedKeyName, pitchKeyFifths);
        }
    }
    const double metconCapacityQuarter
        = static_cast<double>(meterCountForMetcon) * (4.0 / static_cast<double>(meterUnitForMetcon));
    std::unordered_map<int, double> metconTimingByOrder;
    for (size_t i = 0; i < m_parsedDocument.m_voiceEvents.size(); ++i) {
        const auto &ev = m_parsedDocument.m_voiceEvents.at(i);
        if (ev.m_kind != VEK::TimingControl || ev.m_timeDuration <= 0.0) {
            continue;
        }
        int ownerIdx = -1;
        for (size_t j = i + 1; j < m_parsedDocument.m_voiceEvents.size(); ++j) {
            const auto &cand = m_parsedDocument.m_voiceEvents.at(j);
            if (cand.m_kind == VEK::Barline || cand.m_kind == VEK::RepeatStart || cand.m_kind == VEK::RepeatEnd
                || cand.m_kind == VEK::RepeatBoth) {
                break;
            }
            if (cand.m_kind == VEK::NoteSymbol || cand.m_kind == VEK::RestSymbol) {
                ownerIdx = static_cast<int>(j);
                break;
            }
        }
        if (ownerIdx < 0) {
            for (size_t j = i; j > 0; --j) {
                const auto &cand = m_parsedDocument.m_voiceEvents.at(j - 1);
                if (cand.m_kind == VEK::Barline || cand.m_kind == VEK::RepeatStart || cand.m_kind == VEK::RepeatEnd
                    || cand.m_kind == VEK::RepeatBoth) {
                    break;
                }
                if (cand.m_kind == VEK::NoteSymbol || cand.m_kind == VEK::RestSymbol) {
                    ownerIdx = static_cast<int>(j - 1);
                    break;
                }
            }
        }
        if (ownerIdx >= 0) {
            const auto &owner = m_parsedDocument.m_voiceEvents.at(static_cast<size_t>(ownerIdx));
            metconTimingByOrder[owner.m_order] = ev.m_timeDuration;
        }
    }
    std::unordered_map<int, double> metconQuarterByMeasure;
    for (const auto &ev : m_parsedDocument.m_resolvedEvents) {
        if (ev.m_kind == VEK::NoteSymbol || ev.m_kind == VEK::RestSymbol) {
            double metconQuarter = ev.m_durationBeat;
            const auto timingIt = metconTimingByOrder.find(ev.m_order);
            if (timingIt != metconTimingByOrder.end() && timingIt->second > 0.0) {
                metconQuarter = timingIt->second;
            }
            metconQuarterByMeasure[ev.m_measure] += std::max(0.0, metconQuarter);
        }
    }
    std::unordered_map<int, std::string> meterDirectiveTextByOrder;
    for (const auto &ev : m_parsedDocument.m_voiceEvents) {
        if (ev.m_kind == VEK::MeterDirective) {
            meterDirectiveTextByOrder[ev.m_order] = ev.m_text;
        }
    }
    std::unordered_map<int, std::pair<int, int>> meterDirectiveByMeasure;
    for (const auto &indexed : m_parsedDocument.m_indexedElements) {
        if (indexed.m_kind != VEK::MeterDirective) {
            continue;
        }
        int meterCount = 0;
        int meterUnit = 0;
        const auto textIt = meterDirectiveTextByOrder.find(indexed.m_order);
        if (textIt == meterDirectiveTextByOrder.end()) {
            continue;
        }
        if (!ParseVoiceMeterDirective(textIt->second, meterCount, meterUnit)) {
            continue;
        }
        if (indexed.m_measure <= 0 || indexed.m_measure > maxMeasure) {
            continue;
        }
        if (!meterDirectiveByMeasure.contains(indexed.m_measure)) {
            meterDirectiveByMeasure.emplace(indexed.m_measure, std::make_pair(meterCount, meterUnit));
        }
    }
    for (int measureNo = 1; measureNo <= maxMeasure; ++measureNo) {
        Measure *measure = new Measure(MEASURED, measureNo);
        measure->SetN(std::to_string(measureNo));
        if (metconCapacityQuarter > 0.0) {
            const double sumQuarter = metconQuarterByMeasure.contains(measureNo) ? metconQuarterByMeasure[measureNo] : 0.0;
            if (sumQuarter + 1.0e-6 < metconCapacityQuarter) {
                measure->SetMetcon(BOOLEAN_false);
            }
        }
        if (!m_parsedDocument.m_leftBoundaryIndexByMeasure.empty()
            && measureNo < static_cast<int>(m_parsedDocument.m_leftBoundaryIndexByMeasure.size())) {
            const int leftIdx = m_parsedDocument.m_leftBoundaryIndexByMeasure.at(static_cast<size_t>(measureNo));
            if (leftIdx >= 0) {
                const std::string &text = m_parsedDocument.m_barlineBoundaries.at(static_cast<size_t>(leftIdx)).m_text;
                if (text == "|:") {
                    measure->SetLeft(BARRENDITION_rptstart);
                }
            }
        }
        if (!m_parsedDocument.m_rightBoundaryIndexByMeasure.empty()
            && measureNo < static_cast<int>(m_parsedDocument.m_rightBoundaryIndexByMeasure.size())) {
            const int rightIdx = m_parsedDocument.m_rightBoundaryIndexByMeasure.at(static_cast<size_t>(measureNo));
            if (rightIdx >= 0) {
                const std::string &text = m_parsedDocument.m_barlineBoundaries.at(static_cast<size_t>(rightIdx)).m_text;
                if (text == ":|") {
                    measure->SetRight(BARRENDITION_rptend);
                }
                else if (text == "|]") {
                    measure->SetRight(BARRENDITION_end);
                }
                else if (text == "||" || text == "||/") {
                    measure->SetRight(BARRENDITION_dbl);
                }
            }
        }
        Staff *staff = new Staff(1);
        Layer *layer = new Layer();
        layer->SetN(1);
        staff->AddChild(layer);
        measure->AddChild(staff);
        section->AddChild(measure);
        measures.push_back(measure);
        layers.push_back(layer);
    }
    if (!meterDirectiveByMeasure.empty()) {
        std::vector<int> insertionMeasures;
        insertionMeasures.reserve(meterDirectiveByMeasure.size());
        for (const auto &entry : meterDirectiveByMeasure) {
            if (entry.first > 0 && entry.first <= static_cast<int>(measures.size())) {
                insertionMeasures.push_back(entry.first);
            }
        }
        std::sort(insertionMeasures.begin(), insertionMeasures.end());
        insertionMeasures.erase(std::unique(insertionMeasures.begin(), insertionMeasures.end()), insertionMeasures.end());
        for (int measureNo : insertionMeasures) {
            const auto [meterCount, meterUnit] = meterDirectiveByMeasure.at(measureNo);
            ScoreDef *localScoreDef = new ScoreDef();
            MeterSig *meterSig = new MeterSig();
            meterSig->IsAttribute(false);
            meterSig->SetCount({ { meterCount }, MeterCountSign::None });
            meterSig->SetUnit(meterUnit);
            localScoreDef->AddChild(meterSig);
            section->InsertBefore(measures.at(static_cast<size_t>(measureNo - 1)), localScoreDef);
        }
    }

    auto estimateTempoMmFromTimingControl = [&]() {
        std::vector<double> candidates;
        candidates.reserve(64);
        for (size_t i = 0; i < m_parsedDocument.m_voiceEvents.size(); ++i) {
            const auto &ev = m_parsedDocument.m_voiceEvents.at(i);
            if (ev.m_kind != VEK::TimingControl || ev.m_timeDuration <= 0.0) {
                continue;
            }
            int ownerIdx = -1;
            for (size_t j = i + 1; j < m_parsedDocument.m_voiceEvents.size(); ++j) {
                const auto &cand = m_parsedDocument.m_voiceEvents.at(j);
                if (cand.m_kind == VEK::Barline || cand.m_kind == VEK::RepeatEnd || cand.m_kind == VEK::RepeatBoth
                    || cand.m_kind == VEK::RepeatStart) {
                    break;
                }
                if (cand.m_kind == VEK::NoteSymbol || cand.m_kind == VEK::RestSymbol) {
                    ownerIdx = static_cast<int>(j);
                    break;
                }
            }
            if (ownerIdx < 0) {
                for (size_t j = i; j > 0; --j) {
                    const auto &cand = m_parsedDocument.m_voiceEvents.at(j - 1);
                    if (cand.m_kind == VEK::Barline || cand.m_kind == VEK::RepeatEnd || cand.m_kind == VEK::RepeatBoth
                        || cand.m_kind == VEK::RepeatStart) {
                        break;
                    }
                    if (cand.m_kind == VEK::NoteSymbol || cand.m_kind == VEK::RestSymbol) {
                        ownerIdx = static_cast<int>(j - 1);
                        break;
                    }
                }
            }
            if (ownerIdx < 0) {
                continue;
            }
            const auto &owner = m_parsedDocument.m_voiceEvents.at(static_cast<size_t>(ownerIdx));
            const std::string ownerStripped = RemoveBalancedControlBlocks(owner.m_text);
            double ownerQuarter = ParseVoiceSymbolBeatUnitStripped(ownerStripped);
            data_DURATION explicitDur = DURATION_4;
            int explicitDots = 0;
            double explicitQuarter = 1.0;
            if (ParseVoiceExplicitDurationFromMarkersStripped(ownerStripped, explicitDur, explicitDots, explicitQuarter)) {
                ownerQuarter = explicitQuarter;
            }
            ownerQuarter = std::max(1.0 / 64.0, ownerQuarter);
            const double bpm = 60.0 * ownerQuarter / ev.m_timeDuration;
            if (std::isfinite(bpm) && bpm >= 20.0 && bpm <= 320.0) {
                candidates.push_back(bpm);
            }
        }
        if (candidates.empty()) {
            return 0.0;
        }
        std::sort(candidates.begin(), candidates.end());
        const size_t mid = candidates.size() / 2;
        if (candidates.size() % 2 == 1) {
            return std::round(candidates.at(mid));
        }
        return std::round((candidates.at(mid - 1) + candidates.at(mid)) * 0.5);
    };
    if (!measures.empty()) {
        double tempoMm = 0.0;
        data_DURATION mmUnit = DURATION_4;
        bool hasTempoFromExpression = false;
        const auto expressionIter = m_parsedDocument.m_titles.find("Expression");
        if (expressionIter != m_parsedDocument.m_titles.end()) {
            hasTempoFromExpression = ParseExpressionTempo(expressionIter->second.m_text, tempoMm, mmUnit);
        }
        if (!hasTempoFromExpression) {
            tempoMm = estimateTempoMmFromTimingControl();
            mmUnit = DURATION_4;
            if (tempoMm <= 0.0) {
                tempoMm = 88.0;
            }
        }
        if (tempoMm > 0.0) {
            Tempo *tempo = new Tempo();
            tempo->SetMm(tempoMm);
            tempo->SetMmUnit(mmUnit);
            tempo->SetTstamp(1.0);
            tempo->SetStaff(tempo->AttStaffIdent::StrToXsdPositiveIntegerList("1"));
            if (mmUnit == DURATION_4) {
                Rend *tempoGlyphRend = new Rend();
                tempoGlyphRend->SetGlyphAuth("smufl");
                Text *tempoGlyphText = new Text();
                tempoGlyphText->SetText(UTF8to32("\xEE\xB2\xA5"));
                tempoGlyphRend->AddChild(tempoGlyphText);
                tempo->AddChild(tempoGlyphRend);
            }
            std::ostringstream mmText;
            if (std::fabs(tempoMm - std::round(tempoMm)) < 1.0e-6) {
                mmText << " = " << static_cast<int>(std::lround(tempoMm));
            }
            else {
                mmText << " = " << std::fixed << std::setprecision(2) << tempoMm;
                std::string mmTextStr = mmText.str();
                while (!mmTextStr.empty() && mmTextStr.back() == '0') mmTextStr.pop_back();
                if (!mmTextStr.empty() && mmTextStr.back() == '.') mmTextStr.pop_back();
                mmText.str(std::string());
                mmText.clear();
                mmText << mmTextStr;
            }
            Text *tempoValueText = new Text();
            tempoValueText->SetText(UTF8to32(mmText.str()));
            tempo->AddChild(tempoValueText);
            measures.front()->InsertChild(tempo, 0);
        }
    }

    // M8 阶段二（部分）：基于 ResolvedEvent 映射 rest 符号；note 暂保留以保证纯映射原则（稍后接入）。
    static constexpr int kJpwabcPpq = 480;
    auto quarterToPpq = [&](double quarter) -> int {
        const double clamped = std::max(0.0, quarter);
        return std::max(1, static_cast<int>(std::lround(clamped * static_cast<double>(kJpwabcPpq))));
    };

    int restCount = 0;
    int noteCount = 0;
    struct ActiveTupletContext {
        Tuplet *m_tuplet = nullptr;
        Layer *m_layer = nullptr;
    };
    std::vector<ActiveTupletContext> activeTupletStack;
    auto defaultTupletNumbase = [](int tupletNum) {
        switch (tupletNum) {
            case 2:
            case 4:
            case 8:
            case 9:
                return 3;
            default:
                return 2;
        }
    };
    auto getCurrentTupletForLayer = [&](Layer *layer) -> Tuplet * {
        if (activeTupletStack.empty()) {
            return nullptr;
        }
        ActiveTupletContext &top = activeTupletStack.back();
        if (top.m_layer != layer) {
            return nullptr;
        }
        return top.m_tuplet;
    };
    auto openTupletContext = [&](Layer *layer, int groupSize) {
        if (!layer || groupSize <= 1) {
            return;
        }
        Tuplet *tuplet = new Tuplet();
        tuplet->SetNum(groupSize);
        tuplet->SetNumbase(defaultTupletNumbase(groupSize));
        Tuplet *parentTuplet = getCurrentTupletForLayer(layer);
        if (parentTuplet) {
            parentTuplet->AddChild(tuplet);
        }
        else {
            layer->AddChild(tuplet);
        }
        ActiveTupletContext ctx;
        ctx.m_tuplet = tuplet;
        ctx.m_layer = layer;
        activeTupletStack.push_back(ctx);
    };
    auto closeTupletContext = [&](Layer *layer) {
        if (activeTupletStack.empty()) {
            return;
        }
        ActiveTupletContext &top = activeTupletStack.back();
        if (top.m_layer != layer) {
            return;
        }
        activeTupletStack.pop_back();
    };
    auto getTupletScaleForLayer = [&](Layer *layer) -> double {
        if (!layer) {
            return 1.0;
        }
        double scale = 1.0;
        for (const auto &ctx : activeTupletStack) {
            if (ctx.m_layer != layer || !ctx.m_tuplet || !ctx.m_tuplet->HasNum() || !ctx.m_tuplet->HasNumbase()) {
                continue;
            }
            const int num = ctx.m_tuplet->GetNum();
            const int numbase = ctx.m_tuplet->GetNumbase();
            if (num > 0 && numbase > 0) {
                scale *= static_cast<double>(numbase) / static_cast<double>(num);
            }
        }
        return scale;
    };
    int pendingTupletGroupSizeFromEvent = 0;
    // 预计算 (measure,order) -> groupId 映射，便于按 BeamGroups 分发
    std::unordered_map<std::string, int> beamGroupByKey;
    auto makeKey = [](int m, int o) {
        return std::to_string(m) + ":" + std::to_string(o);
    };
    for (size_t gi = 0; gi < m_parsedDocument.m_beamGroups.size(); ++gi) {
        const auto &g = m_parsedDocument.m_beamGroups.at(gi);
        for (const auto &ref : g.m_notes) {
            beamGroupByKey[makeKey(ref.m_measure, ref.m_eventOrder)] = static_cast<int>(gi);
        }
    }
    // 每个 groupId 收集一条 Note* 链表（按事件出现顺序）
    std::unordered_map<int, std::vector<Note *>> beamNotesByGroup;
    for (const auto &ev : m_parsedDocument.m_resolvedEvents) {
        if (ev.m_measure <= 0 || ev.m_measure > static_cast<int>(layers.size())) {
            continue;
        }
        Layer *layer = layers.at(static_cast<size_t>(ev.m_measure - 1));
        if (ev.m_kind == VEK::TupletStart) {
            int groupSize = 0;
            if (ParseVoiceTupletStart(ev.m_text, groupSize) && groupSize > 1) {
                pendingTupletGroupSizeFromEvent = groupSize;
            }
            continue;
        }
        if (ev.m_kind == VEK::RestSymbol) {
            bool tupletOpenedFromEvent = false;
            if (pendingTupletGroupSizeFromEvent > 1) {
                openTupletContext(layer, pendingTupletGroupSizeFromEvent);
                pendingTupletGroupSizeFromEvent = 0;
                tupletOpenedFromEvent = true;
            }
            const std::string strippedToken = RemoveBalancedControlBlocks(ev.m_text);
            const int maxDotsByToken = std::clamp(
                static_cast<int>(std::count(strippedToken.begin(), strippedToken.end(), '.')), 0, 2);
            const QuantizedDuration q = QuantizeQuarterDurationPolicy(ev.m_durationBeat, maxDotsByToken);
            Rest *rest = new Rest();
            rest->SetDur(q.m_dur);
            if (q.m_dots > 0) rest->SetDots(q.m_dots);
            rest->SetDurPpq(quarterToPpq(q.m_quarter * getTupletScaleForLayer(layer)));
            Tuplet *currentTuplet = getCurrentTupletForLayer(layer);
            if (currentTuplet) {
                currentTuplet->AddChild(rest);
            }
            else {
                layer->AddChild(rest);
            }
            if (tupletOpenedFromEvent && ev.m_text.find(')') != std::string::npos) {
                closeTupletContext(layer);
            }
            ++restCount;
        }
        else if (ev.m_kind == VEK::NoteSymbol) {
            bool tupletOpenedFromEvent = false;
            if (pendingTupletGroupSizeFromEvent > 1) {
                openTupletContext(layer, pendingTupletGroupSizeFromEvent);
                pendingTupletGroupSizeFromEvent = 0;
                tupletOpenedFromEvent = true;
            }
            std::vector<VoiceRenderableAtom> atoms = ParseVoiceRenderableAtoms(ev.m_text);
            if (atoms.empty()) {
                continue;
            }
            // 仅将首个音高原子作为该事件的 beam 锚点；其余原子直接落盘
            Note *firstNote = nullptr;
            bool firstNoteInsideTuplet = false;
            const std::string strippedToken = RemoveBalancedControlBlocks(ev.m_text);
            const int maxDotsByToken = std::clamp(
                static_cast<int>(std::count(strippedToken.begin(), strippedToken.end(), '.')), 0, 2);
            for (size_t idx = 0; idx < atoms.size(); ++idx) {
                const auto &atom = atoms.at(idx);
                if (atom.m_isRest) {
                    continue;
                }
                if (atom.m_tupletStartGroupSize > 1) {
                    openTupletContext(layer, atom.m_tupletStartGroupSize);
                }
                const QuantizedDuration q = QuantizeQuarterDurationPolicy(ev.m_durationBeat, maxDotsByToken);
                Note *note = new Note();
                note->SetDur(q.m_dur);
                if (q.m_dots > 0) note->SetDots(q.m_dots);
                note->SetDurPpq(quarterToPpq(q.m_quarter * getTupletScaleForLayer(layer)));
                data_PITCHNAME resolvedPname = PitchNameFromScaleDegree(atom.m_scaleDegree);
                int resolvedOct = 4 + atom.m_octaveShift;
                bool usedConvertedPitch = false;
                int targetAlter = atom.m_accidental;
                int keyAlter = 0;
                #if VRV_HAS_JPW_PITCH_CONVERT
                if (!atom.m_isCrossHeadNote) {
                    JPWFixedPitch convertedPitch;
                    if (ConvertSolmizationToFixedPitch(pitchKeyName, atom.m_scaleDegree, atom.m_accidental,
                            atom.m_octaveShift * 12, JPWSolmizationMode::MovableDoMajor,
                            JPWSpellingPreference::AutoByKey, convertedPitch, nullptr)) {
                        usedConvertedPitch = true;
                        resolvedPname = PitchNameFromChar(convertedPitch.m_pname);
                        resolvedOct = convertedPitch.m_oct;
                        targetAlter = convertedPitch.m_accidAlter;
                        keyAlter = KeyAlterForPname(resolvedPname, pitchKeyFifths);
                    }
                }
                #endif
                note->SetPname(resolvedPname);
                note->SetOct(resolvedOct);
                if (atom.m_isCrossHeadNote) {
                    data_HEADSHAPE headShape;
                    headShape.SetHeadShapeList(HEADSHAPE_list_x);
                    note->SetHeadShape(headShape);
                }
                int writtenAlter = 0;
                bool shouldWriteAccid = false;
                if (atom.m_hasExplicitAccidental) {
                    shouldWriteAccid = true;
                    writtenAlter = atom.m_accidental;
                }
                else if (usedConvertedPitch) {
                    if (targetAlter != keyAlter) {
                        shouldWriteAccid = true;
                        writtenAlter = targetAlter;
                    }
                }
                else if (atom.m_accidental != 0) {
                    shouldWriteAccid = true;
                    writtenAlter = atom.m_accidental;
                }
                if (shouldWriteAccid) {
                    data_ACCIDENTAL_WRITTEN accidWritten = ACCIDENTAL_WRITTEN_NONE;
                    if (AccidentalFromAlter(writtenAlter, accidWritten)) {
                        Accid *accid = new Accid();
                        accid->SetAccid(accidWritten);
                        note->AddChild(accid);
                    }
                }
                if (idx == 0) {
                    firstNote = note;
                }
                Tuplet *currentTuplet = getCurrentTupletForLayer(layer);
                if (currentTuplet) {
                    if (idx == 0) {
                        firstNoteInsideTuplet = true;
                    }
                    currentTuplet->AddChild(note);
                }
                else {
                    layer->AddChild(note);
                }
                ++noteCount;
                if (atom.m_tupletEnd) {
                    closeTupletContext(layer);
                }
            }
            if (firstNote && !firstNoteInsideTuplet) {
                const auto it = beamGroupByKey.find(makeKey(ev.m_measure, ev.m_order));
                if (it != beamGroupByKey.end()) {
                    beamNotesByGroup[it->second].push_back(firstNote);
                }
            }
            if (tupletOpenedFromEvent && ev.m_text.find(')') != std::string::npos) {
                closeTupletContext(layer);
            }
        }
    }

    // 落盘 BeamGroups：逐组创建 Beam 并附加已采集的 Note*
    for (const auto &entry : beamNotesByGroup) {
        const int groupId = entry.first;
        const std::vector<Note *> &notes = entry.second;
        if (notes.size() < 2) {
            continue;
        }
        const int measure = m_parsedDocument.m_beamGroups.at(static_cast<size_t>(groupId)).m_measure;
        if (measure <= 0 || measure > static_cast<int>(layers.size())) {
            continue;
        }
        Layer *layer = layers.at(static_cast<size_t>(measure - 1));
        Beam *beam = new Beam();
        for (Note *n : notes) {
            beam->AddChild(n);
        }
        layer->AddChild(beam);
    }

    // EndingRanges：将区间内的小节包裹到 Ending 下（纯映射，不做修补）
    int endingCount = 0;
    if (!m_parsedDocument.m_endingRanges.empty()) {
        int lastWrappedMeasure = 0;
        int ordinal = 1;
        for (const auto &range : m_parsedDocument.m_endingRanges) {
            const int startMeasure = std::max(1, range.m_startMeasure);
            const int endMeasure = std::min(maxMeasure, range.m_endMeasure);
            if (startMeasure > endMeasure || startMeasure <= lastWrappedMeasure) {
                continue;
            }
            Ending *ending = new Ending();
            const std::string n = range.m_number.empty() ? std::to_string(ordinal) : range.m_number;
            ending->SetN(n);
            section->InsertBefore(measures.at(static_cast<size_t>(startMeasure - 1)), ending);
            for (int m = startMeasure; m <= endMeasure; ++m) {
                section->DetachChild(measures.at(static_cast<size_t>(m - 1))->GetIdx());
                ending->AddChild(measures.at(static_cast<size_t>(m - 1)));
            }
            lastWrappedMeasure = endMeasure;
            ++ordinal;
            ++endingCount;
        }
        int fallback = 1;
        for (Object *child : section->GetChildrenForModification()) {
            if (child && child->Is(ENDING)) {
                Ending *ending = vrv_cast<Ending *>(child);
                if (!ending->HasN()) {
                    ending->SetN(std::to_string(fallback));
                }
                ++fallback;
            }
        }
    }
    {
        int measureNumberOffset = 0;
        for (size_t i = 0; i < measures.size(); ++i) {
            Measure *measure = measures.at(i);
            const int displayMeasureNo = static_cast<int>(i) + 1 + measureNumberOffset;
            measure->SetN(std::to_string(displayMeasureNo));
            int repeatedCount = 1;
            MultiRest *multiRest = vrv_cast<MultiRest *>(measure->FindDescendantByType(MULTIREST));
            if (multiRest && multiRest->HasNum()) {
                repeatedCount = std::max(1, multiRest->GetNum());
            }
            else {
                MRpt *mRpt = vrv_cast<MRpt *>(measure->FindDescendantByType(MRPT));
                if (mRpt && mRpt->HasNum()) {
                    repeatedCount = std::max(1, mRpt->GetNum());
                }
            }
            if (repeatedCount > 1) {
                measureNumberOffset += (repeatedCount - 1);
            }
        }
    }

    std::ostringstream msg;
    msg << "Semantic export (partial): rests=" << restCount << ", notes=" << noteCount
        << ", beams=" << beamNotesByGroup.size() << ", endings=" << endingCount;
    if (m_parseLog) LogInfo("%s", msg.str().c_str());

    return true;
}

} // namespace vrv
