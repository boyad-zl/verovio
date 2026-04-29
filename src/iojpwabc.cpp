/////////////////////////////////////////////////////////////////////////////
// Name:        iojpwabc.cpp
// Author:      Verovio contributors
// Created:     2026
// Copyright (c) Authors and others. All rights reserved.
/////////////////////////////////////////////////////////////////////////////
//
// JPW-ABC 输入解析器——解析流水线核心（前 8 步）。
//
// 解析流水线（按执行顺序）：
//   1. Preprocess             — 换行/编码规范化、注释剔除
//   2. ScanSections           — 按 .Section 切割 7 个节
//   3. BuildIntermediateRepresentation — 构建 ParsedDocument IR 基座
//   4. Parse{Options|Fonts|Title|Words|Attachments|Page|Voice}
//                             — 各节专属语法解析
//   5. BuildVoiceChunkIndex   — Voice token 按行建块索引
//   6. ScanBarlineBoundaries  — 最长匹配扫描小节线（M3）
//   7. BuildMeasureGraph      — 基于边界构建小节图（M4）
//   8. ParseVoiceEvents       — Voice token 归约为事件流
//   9. BuildVoiceElementIndex — 建立全量 elementIndex（含小节线/换行指令）
//  10. ResolveAttachmentBindingsByElementIndex — Attachment 两阶段绑定
//  11. ResolveDurations       — 时值统一解析层（M1）
//  12. MeasureDurationAudit   — 小节守恒审计（M2，不阻断）
//  13. BuildEndingRanges      — Ending 区间化（M5，不阻断）
//  14. PlanBeams              — Beam 规划（M6，不阻断）
//  15. AssignBarlineOwnership — 小节线归属落盘（M7）
//  16. ValidateCrossSectionSemantics — 跨节语义校验
//  17. BuildMinimalDoc / BuildDocFromSemanticGraph
//                             — 映射为 Verovio Doc（见 iojpwabc_doc.cpp）
//
// 匿名命名空间（namespace {}）内为各阶段共用的纯函数工具集：
//   - 字符串规范化与 CSV 解析
//   - Token 判断（小节线/括号/指令/符号等）
//   - 音高与时值计算（唱名→固定音高、量化、升降号）
//   - 歌词单元分割与 Attachment 编码解析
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

//=========================================================================
// §1  字符串工具：规范化 / Trim / CSV 分割
//=========================================================================

// 归一化常见的 UTF-8 空白与杂质字符，避免后续语法阶段把"看不见的字符"误判为内容。
// 处理的特殊字节序列：
//   0x00          — NUL，直接丢弃
//   0xC2 0xA0     — NBSP（U+00A0），替换为普通空格
//   0xE3 0x80 0x80 — 全角空格（U+3000），替换为普通空格
//   0xEF 0xBB 0xBF — UTF-8 BOM，丢弃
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

// 判断字节是否应被 Trim 丢弃（ASCII 空白或 NUL）。
bool IsTrimSpaceByte(unsigned char ch)
{
    return (ch == 0x00) || (std::isspace(ch) != 0);
}

// 先做 UTF-8 规范化，再去除首尾空白/NUL，返回副本。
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

/**
 * @brief Check whether text is fully wrapped by one balanced outer brace pair.
 * @param value Trimmed text candidate.
 * @return True when value begins with '{', ends with '}', and the first '{' matches the last '}'.
 */
bool IsFullyWrappedByOuterBraces(const std::string &value)
{
    if (value.size() < 2 || value.front() != '{' || value.back() != '}') {
        return false;
    }
    int depth = 0;
    for (size_t i = 0; i < value.size(); ++i) {
        const char ch = value.at(i);
        if (ch == '{') {
            ++depth;
            continue;
        }
        if (ch != '}') {
            continue;
        }
        --depth;
        if (depth < 0) {
            return false;
        }
        // Depth can return to zero only at the final closing brace,
        // otherwise the string is not wrapped by one outer pair.
        if (depth == 0 && i != (value.size() - 1)) {
            return false;
        }
    }
    return depth == 0;
}

/**
 * @brief Strip optional repeated outer brace pairs from a Title-like text payload.
 * @param value Raw text after '=' in a Title entry.
 * @return Trimmed text; repeatedly removes one full outer "{}" layer when present.
 */
std::string StripOptionalOuterBraces(const std::string &value)
{
    std::string normalized = TrimCopy(value);
    while (IsFullyWrappedByOuterBraces(normalized)) {
        normalized = TrimCopy(normalized.substr(1, normalized.size() - 2));
    }
    return normalized;
}

// 简单逗号分割（不跳过嵌套括号），各项均经 Trim 处理。
// 例："A , B,C" → {"A", "B", "C"}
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

//=========================================================================
// §2  基本类型解析：整数 / 浮点 / 布尔 / 字体样式
//=========================================================================

// 严格解析整数：必须完整匹配 `^[+-]?[0-9]+$`，拒绝浮点与空串。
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

// 严格解析浮点数：使用 strtod，要求整串被消费且非空。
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

// 仅接受 "True" / "False"（大小写敏感），符合 JPWABC 布尔字面量规范。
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

//=========================================================================
// §3  Attachment token 判断工具
//=========================================================================

// 检查 text 是否以 left 开头、right 结尾（最小长度 2）。
bool IsWrappedToken(const std::string &text, char left, char right)
{
    return (text.size() >= 2) && (text.front() == left) && (text.back() == right);
}

// 判断是否为 Attachment 花括号 token，如 {xxx}。allowEmpty=true 时允许空载荷。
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

// 判断是否为占位 token：[UDLR]（方向集合，各字母最多出现一次）。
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

// 判断是否为 Unicode 转义 token：载荷全部由 \xHHHH 或 \n 组成。
// 例：{\x4e2d\x6587} 代表汉字"中文"。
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

// 判断是否为颜色 token：$RRGGBB 或 $RRGGBBAA（十六进制，不区分大小写）。
bool IsAttachmentColorToken(const std::string &text)
{
    static const std::regex colorRegex("^\\$[0-9A-Fa-f]{6}([0-9A-Fa-f]{2})?$");
    return std::regex_match(text, colorRegex);
}

// 读取环境变量 JPWABC_ATTACHMENTS_STRICT，非零/非空/非 false 时返回 true。
// 严格模式下，Attachment 语法错误会终止解析而不是 warning。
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

// 读取环境变量 JPWABC_ATTACHMENTS_IGNORE_BRANCH，开启后 Branch 附件将仅告警并忽略。
bool IsBranchAttachmentIgnoreMode()
{
    const char *value = std::getenv("JPWABC_ATTACHMENTS_IGNORE_BRANCH");
    if (value == nullptr) {
        return false;
    }
    std::string normalized(value);
    std::transform(normalized.begin(), normalized.end(), normalized.begin(),
        [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    return normalized == "1" || normalized == "true" || normalized == "yes" || normalized == "on";
}

//=========================================================================
// §4  Unicode 编码工具：UTF-8 写入与 \xHHHH 解码
//=========================================================================

// 将 Unicode 码点编码为 UTF-8 字节序列追加到 target。
// 支持 BMP（0–0xFFFF）及辅助平面（0x10000–0x10FFFF），超出范围的码点静默忽略。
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

// 将 {\xHHHH\xHHHH...} 格式的 Unicode 转义 token 解码为 UTF-8 字符串。
// 若不符合格式，原样返回 token（不报错）。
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

/**
 * @brief Check whether Text attachment payload is a control token that should be ignored.
 * @param payload The second CSV field in Text attachment.
 * @return true if payload starts with "{cpo:", "{cp0:", "{cnn:" or "{hpf:"
 * (case-insensitive, surrounding spaces ignored).
 */
bool IsIgnoredTextControlPayload(const std::string &payload)
{
    const std::string trimmed = TrimCopy(payload);
    std::string normalized;
    normalized.reserve(trimmed.size());
    for (const unsigned char ch : trimmed) {
        normalized.push_back(static_cast<char>(std::tolower(ch)));
    }
    return normalized.rfind("{cpo:", 0) == 0 || normalized.rfind("{cp0:", 0) == 0
        || normalized.rfind("{cnn:", 0) == 0 || normalized.rfind("{hpf:", 0) == 0;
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
    auto isAsciiWordCore = [](char32_t ch) {
        if (ch > 0x7F) {
            return false;
        }
        const unsigned char uc = static_cast<unsigned char>(ch);
        return std::isalnum(uc) || ch == U'\'';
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
            std::u32string compactPayload;
            int underscoreCount = 0;
            for (const char32_t cp : payload) {
                if (cp == U'_') {
                    ++underscoreCount;
                    continue;
                }
                if ((cp == U' ') || (cp == U'\t') || (cp == U'\r') || (cp == U'\n')) {
                    continue;
                }
                compactPayload.push_back(cp);
            }
            if (!compactPayload.empty()) {
                units.push_back(UTF32to8(compactPayload));
            }
            else {
                for (int i = 0; i < underscoreCount; ++i) {
                    units.push_back("/");
                }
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
        if (isAsciiWordCore(ch)) {
            std::u32string token;
            size_t cursor = i;
            while (cursor < text.size() && isAsciiWordCore(text.at(cursor))) {
                token.push_back(text.at(cursor));
                ++cursor;
                if (cursor < text.size() && text.at(cursor) == U'-' && (cursor + 1) < text.size()
                    && isAsciiWordCore(text.at(cursor + 1))) {
                    token.push_back(U'-');
                    ++cursor;
                    break;
                }
            }
            if (cursor < text.size() && isWordsPunctuation(text.at(cursor))) {
                token.push_back(text.at(cursor));
                ++cursor;
            }
            units.push_back(UTF32to8(token));
            i = cursor - 1;
            continue;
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

//=========================================================================
// §5  Voice Token 识别与平衡括号扫描
//=========================================================================

// "/" 是 Words 节歌词对齐的跳过符号。
bool IsWordsSkipSymbol(const std::string &unit)
{
    return unit == "/";
}

// 从 line[start] 开始扫描，找到与 openChar 配对的 closeChar 位置，
// 成功时将 endExclusive 设为配对 closeChar 的下一位置并返回 true。
// 不支持跨行扫描——调用方需保证 line 在同一行内。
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

// 前置声明：用于在词法前阶段判断 [] 是否为“应跳过的小语法岛”。
bool ParseVoiceGraceMarker(const std::string &text, bool &isAfterGrace);
bool ParseVoiceChordBracketToken(const std::string &text);

/**
 * @brief Replace double-quoted Voice text with spaces while preserving columns.
 *
 * The returned string keeps the same length as input so line/column mapping stays stable.
 * Characters inside `"`...`"` (including quotes) are blanked and ignored by later scanners.
 */
std::string MaskVoiceQuotedText(const std::string &line)
{
    std::string masked = line;
    bool inQuote = false;
    for (size_t i = 0; i < line.size(); ++i) {
        const char ch = line.at(i);
        if (!inQuote) {
            if (ch == '"') {
                inQuote = true;
                masked[i] = ' ';
            }
            continue;
        }

        masked[i] = ' ';
        if (ch == '"' && (i == 0 || line.at(i - 1) != '\\')) {
            inQuote = false;
        }
    }
    return masked;
}

// 构建“同一行内需屏蔽小节线识别”的掩码。
// 仅屏蔽 {} / [] / $() 语法岛，不屏蔽普通圆括号。
// 原因：普通圆括号在 JPWABC Voice 中主要表示括号语义（slur/tie），
// 其中出现的 '|' 仍应作为真实小节线参与切分。
std::vector<bool> BuildSameLineParenMask(const std::string &line)
{
    std::vector<bool> mask(line.size(), false);
    for (size_t i = 0; i < line.size(); ++i) {
        const char ch = line.at(i);
        if (ch == '{') {
            size_t end = i;
            if (ParseBalancedToken(line, i, '{', '}', end)) {
                for (size_t p = i; p < end; ++p) {
                    mask[p] = true;
                }
                i = end - 1;
                continue;
            }
        }
        else if (ch == '[') {
            size_t end = i;
            if (ParseBalancedToken(line, i, '[', ']', end)) {
                const std::string candidate = line.substr(i, end - i);
                bool isAfterGrace = false;
                const bool isChordBracket = ParseVoiceChordBracketToken(candidate);
                const bool isGraceBracket = ParseVoiceGraceMarker(candidate, isAfterGrace);
                if (isChordBracket || isGraceBracket) {
                    for (size_t p = i; p < end; ++p) {
                        mask[p] = true;
                    }
                    i = end - 1;
                    continue;
                }
            }
        }
        else if (ch == '$' && (i + 1 < line.size()) && line.at(i + 1) == '(') {
            size_t end = i + 1;
            if (ParseBalancedToken(line, i + 1, '(', ')', end)) {
                for (size_t p = i; p < end; ++p) {
                    mask[p] = true;
                }
                i = end - 1;
                continue;
            }
        }
    }
    return mask;
}

// 判断 Voice token 文本是否包含音符音高（1–7）或 X 形音头占位音（X/x）。
bool IsVoiceNoteSymbol(const std::string &text)
{
    static const std::regex noteRegex(".*([1-7xX]).*");
    return std::regex_match(text, noteRegex);
}

// 判断 Voice token 文本是否为休止符（0/z/Z 及延长线 -）。
bool IsVoiceRestSymbol(const std::string &text)
{
    static const std::regex restRegex(".*([0zZ-]).*");
    return std::regex_match(text, restRegex);
}

// 最长匹配扫描：从 line[pos] 尝试消费一个小节线 token。
// 优先级由 patterns 数组顺序决定（长 pattern 在前）：
//   :|:  > ||/  > ||  > |]  > |/  > |*  > |:  > :|  > |
// 成功时填写 kind/text/consumed 并返回 true。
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

/**
 * @brief Preprocess Voice line before lexical parsing.
 *
 * Steps:
 * 1) Mask double-quoted text with spaces (keep columns stable).
 * 2) If the first non-space fragment is a single "|" barline, mask it as well.
 */
std::string PreprocessVoiceRawLine(const std::string &line)
{
    std::string preprocessed = MaskVoiceQuotedText(line);
    const size_t firstNonSpace = preprocessed.find_first_not_of(" \t\r\n");
    if (firstNonSpace == std::string::npos) {
        return preprocessed;
    }
    std::string kind;
    std::string text;
    size_t consumed = 0;
    if (TryConsumeVoiceBarlineToken(preprocessed, firstNonSpace, kind, text, consumed) && consumed == 1
        && text == "|") {
        for (size_t i = firstNonSpace; i < std::min(preprocessed.size(), firstNonSpace + consumed); ++i) {
            preprocessed[i] = ' ';
        }
    }
    return preprocessed;
}

//=========================================================================
// §6  Voice 指令解析：时值控制、速度、拍号、拍点、换行
//=========================================================================

// 解析 {C:N} 或 {C:N,...} 格式的时值控制块，提取小节拍数 N（四分音符单位）。
// 例：{C:0.5} 表示该位置代表半拍；N 可为带小数的正数。
bool ParseVoiceTimingControl(const std::string &text, double &duration)
{
    static const std::regex timingRegex("^\\{C:([-+]?[0-9]*\\.?[0-9]+)(?:\\s*,\\s*[^}]+)?\\}$");
    std::smatch match;
    if (!std::regex_match(text, match, timingRegex)) {
        return false;
    }
    return ParseDoubleStrict(match.str(1), duration);
}

// 识别需忽略的时值控制块扩展写法，如 {C:x(...)}。
bool ParseVoiceIgnoredTimingControl(const std::string &text)
{
    static const std::regex ignoredTimingRegex(
        "^\\{C:\\s*(?:[xX]|[-+]?[0-9]*\\.?[0-9]+)\\s*\\([^}]*\\)(?:\\s*,\\s*[^}]+)?\\}$");
    return std::regex_match(text, ignoredTimingRegex);
}

// 从 {X=N,...} 格式的表达式中解析速度（MM 值）和时值单位。
// 单位字母映射（不区分大小写）：
//   W→全音符  H→二分  J→四分  E→八分  S→十六分  T→三十二分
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

//=========================================================================
// §7  调性与拍号解析
//=========================================================================

// 将调名（如 "G", "Bb", "F#"）映射为五度圈值（fifths）。
// 大调映射表（调名 → fifths）：
//   Cb=-7  Gb=-6  Db=-5  Ab=-4  Eb=-3  Bb=-2  F=-1
//   C=0   G=1   D=2   A=3   E=4   B=5   F#=6  C#=7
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

// 解析 Title.KeyAndMeters 字段，格式为 {1=G, 4/4}（均可选）。
// 同时填写 keyFifths（五度圈）和 meterCount/meterUnit；至少找到其中一个返回 true。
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

// 从 KeyAndMeters 字段中提取调名字符串（如 "G", "Bb"），不计算 fifths。
// 同时支持旧格式 1=#G 与新格式 1=G#。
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

// 判断是否为连音起始控制块，格式 {(N}，N 必须 > 1。
// 例：{(3} 表示三连音开始。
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

// 判断是否为叠加段标记，格式 {jz|deb|dsb}（不区分大小写）。
// 叠加类型小写输出：jz / deb / dsb。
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

// 判断是否为倚音标记（方括号内，可选前置 h/H 表示后倚音）。
// isAfterGrace=true 对应 [h...] 格式（后倚音/grace-after）。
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

// 判断是否为和弦括号 token：[#b0-7...] 且包含至少一个音高数字 1–7。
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

//=========================================================================
// §8  音高与时值计算：唱名→固定音高、调内变音、时值量化
//=========================================================================

// 单个可渲染原子：从 Voice 文本中解析出的最小音符/休止符单元。
// 一个 token 可产出多个 atom（如和弦 [1 3 5]）。
struct VoiceRenderableAtom {
    bool m_isRest = false;           // true = 休止符（0/z/Z）
    bool m_isCrossHeadNote = false;  // true = X/x 伪音高音符（导出为 head.shape="x"）
    int m_scaleDegree = 1;           // 唱名音阶级（1–7）
    int m_octaveShift = 0;           // 八度偏移：' 为 +1，, 为 -1
    int m_accidental = 0;            // 临时变音：+1=升 0=自然 -1=降
    bool m_hasExplicitAccidental = false; // 是否显式写了升降号
    bool m_tieStart = false;         // 暂未使用，预留
    bool m_tieEnd = false;           // 暂未使用，预留
    int m_chordGroupId = 0;          // 和弦组号（0=非和弦，同组共享时值）
    int m_tupletStartGroupSize = 0;  // 本 atom 开启的连音组大小（0=无）
    bool m_tupletEnd = false;        // 本 atom 是连音组最后一个
    bool m_parenStart = false;       // 本 atom 是括号（tie/slur）起点
    bool m_parenEnd = false;         // 本 atom 是括号（tie/slur）终点
};

std::vector<VoiceRenderableAtom> ParseVoiceRenderableAtoms(const std::string &text);

// 将唱名音阶级（1–7，以 C 大调为基准）映射为 MEI pitch name。
// 音阶级 1→C, 2→D, 3→E, 4→F, 5→G, 6→A, 7→B；超出范围则模 7 处理。
data_PITCHNAME PitchNameFromScaleDegree(int scaleDegree)
{
    static const std::array<data_PITCHNAME, 7> degreeToPitch
        = { PITCHNAME_c, PITCHNAME_d, PITCHNAME_e, PITCHNAME_f, PITCHNAME_g, PITCHNAME_a, PITCHNAME_b };
    const int normalized = ((scaleDegree - 1) % 7 + 7) % 7;
    return degreeToPitch.at(static_cast<size_t>(normalized));
}

// 将 C/D/E/F/G/A/B（不区分大小写）映射为 MEI pitch name。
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

// 给定调名（fifths）和音名，返回调内应有的变音量（+1=升/-1=降/0=自然）。
// 升号顺序（五度圈）：F C G D A E B
// 降号顺序（五度圈）：B E A D G C F
// 例：D 大调（fifths=2）→ F# C#，则 F/C 返回 +1，其余返回 0。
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

// 将数值变音量（-2~+2）转换为 MEI 书写临时记号。
// -2=bb, -1=b, 0=自然, +1=#, +2=x；超出范围返回 false。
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


// 量化后的时值结果：MEI 时值枚举 + 附点数 + 等价四分音符单位数。
struct QuantizedDuration {
    data_DURATION m_dur = DURATION_4;  // MEI 时值枚举
    int m_dots = 0;                    // 附点数（0/1/2）
    double m_quarter = 1.0;            // 等价四分音符数（用于时轴对齐）
};

// 将浮点四分音符数量化到最近的有效 MEI 时值（含 0/1/2 附点）。
// 候选表（四分音符单位，不含附点）：
//   全音符=4  二分=2  四分=1  八分=0.5  十六分=0.25  三十二分=0.125
// 附点系数：0点→×1.0  1点→×1.5  2点→×1.75
// 选取 |quarter - candidate| 最小者；相同时优先更短的候选（数组顺序）。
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

// 判断（已去除控制块后的）token 是否为纯休止符（含 0/z/Z，且不含音符 1–7）。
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

// 先去除 {...} 控制块再判断是否为纯休止符。
bool IsPlainRestLikeSymbol(const std::string &text)
{
    return IsPlainRestLikeSymbolStripped(RemoveBalancedControlBlocks(text));
}

// 计算 Words/锚点索引层的休止对齐单元数量。
// 规则：纯连写休止（如 "00"）按 core 字符数量拆分；
// 若带显式时值标记（_ . - /）则保持单单元。
int CountRestAnchorUnits(const std::string &text)
{
    const std::string stripped = RemoveBalancedControlBlocks(text);
    if (!IsPlainRestLikeSymbolStripped(stripped)) {
        return 1;
    }
    if (stripped.find_first_of("_.-/") != std::string::npos) {
        return 1;
    }
    int restCoreCount = 0;
    for (char ch : stripped) {
        if (ch == '0' || ch == 'z' || ch == 'Z') {
            ++restCoreCount;
        }
    }
    return std::max(1, restCoreCount);
}

/**
 * @brief Count attachment-addressable elements from one Voice symbol token.
 * @param symbolText Raw symbol text in Voice event.
 * @return Number of elements addressable by `@m,n` in this symbol.
 */
int CountAttachmentAddressableElementsInSymbol(const std::string &symbolText)
{
    const std::vector<VoiceRenderableAtom> atoms = ParseVoiceRenderableAtoms(symbolText);
    if (atoms.empty()) {
        return 1;
    }
    std::unordered_set<int> chordGroups;
    int count = 0;
    for (const auto &atom : atoms) {
        if (atom.m_chordGroupId > 0) {
            if (chordGroups.insert(atom.m_chordGroupId).second) {
                ++count;
            }
            continue;
        }
        ++count;
    }
    return std::max(1, count);
}

// 从已去除控制块的 token 中计算拍值（四分音符单位）。
// 规则：每个 '/' 使时值减半；'.' 使时值 ×1.5，'..' 使时值 ×1.75。
// 例："5/" → 0.5（八分），"3." → 1.5（附点四分），基准 1.0=四分。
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

// 从已去除控制块的 token 中解析显式时值标记（- 与 _）。
// 编码规则：
//   -    → 二分音符（2拍）
//   --   → 附点二分（3拍）
//   ---  → 全音符（4拍）
//   _    → 八分（0.5拍）
//   __   → 十六分（0.25拍）
//   + 附点 → 乘以 1.5（单点）或 1.75（双点）
// 返回 false 表示 token 中不含 - 或 _ 时值标记。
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

// 用正则替换去除行内所有 {C:...} 时值控制块，用于索引计数等不需要时值的场景。
std::string RemoveVoiceTimingControlBlocks(const std::string &rawLine)
{
    static const std::regex timingControlRegex("\\{C:([^}]+)\\}");
    return std::regex_replace(rawLine, timingControlRegex, "");
}

// 从 Voice 原子 token 中抽取可渲染单元（音符/休止/升降号/八度偏移/连音起止）。
//
// 状态机要点：
//   - '#' 设置 pendingAccidental=+1；'b' 设置 pendingAccidental=-1；
//     '#b' / 'b#' 可相消为 0（本原文件实现了升降相消逻辑）。
//   - '\'' 使 octaveShift+1；',' 使 octaveShift-1；'g' / 'd' 同上。
//   - '[' / ']' 标记和弦括号范围，同括号内音符共享同一 chordGroupId。
//   - '{(N}' 触发 pendingTupletStartGroupSize，传给下一个音符。
//   - '(' 设置 pendingParenStart；')' 设置 parenEnd（括号判断由上层决定是 tie 还是 slur）。
//
// 输出 atoms 的顺序与输入字符串扫描顺序一致。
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

JPWABCInput::JPWABCInput(Doc *doc) : Input(doc) {}

JPWABCInput::~JPWABCInput() {}

static bool RunJpwabcSelfTests()
{
    int fail = 0;
    auto approx = [](double a, double b) { return std::fabs(a - b) <= 1e-6; };

    if (!approx(ParseVoiceSymbolBeatUnit("5"), 1.0)) {
        LogError("JPWABC selftest: ParseVoiceSymbolBeatUnit(5) != 1.0");
        ++fail;
    }
    if (!approx(ParseVoiceSymbolBeatUnit("5."), 1.5)) {
        LogError("JPWABC selftest: ParseVoiceSymbolBeatUnit(5.) != 1.5");
        ++fail;
    }
    if (!approx(ParseVoiceSymbolBeatUnit("5.."), 1.75)) {
        LogError("JPWABC selftest: ParseVoiceSymbolBeatUnit(5..) != 1.75");
        ++fail;
    }
    {
        const QuantizedDuration q = QuantizeQuarterDurationPolicy(1.0833333, 0);
        if (!(q.m_dur == DURATION_4 && q.m_dots == 0 && approx(q.m_quarter, 1.0))) {
            LogError("JPWABC selftest: QuantizeQuarterDurationPolicy(1.083, no-dots) not (4,0,1.0)");
            ++fail;
        }
    }
    {
        const QuantizedDuration q = QuantizeQuarterDurationPolicy(1.5, 1);
        if (!(q.m_dur == DURATION_4 && q.m_dots == 1 && approx(q.m_quarter, 1.5))) {
            LogError("JPWABC selftest: QuantizeQuarterDurationPolicy(1.5, allow-dots) not (4,1,1.5)");
            ++fail;
        }
    }
    if (fail == 0) {
        LogInfo("JPWABC selftest: all basic tests passed");
        return true;
    }
    return false;
}

bool JPWABCInput::Import(const std::string &data)
{
    // 总流程：预处理 -> 分节 -> IR -> 各节解析 -> 语义校验 -> 映射到最小 Doc。

    // 初始化详细日志开关（环境变量优先，若已由外部设置则保留）
    if (const char *env = std::getenv("JPWABC_VERBOSE")) {
        std::string v(env);
        std::transform(v.begin(), v.end(), v.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
        m_parseLog = (v == "1" || v == "true" || v == "yes" || v == "on");
    }
    if (const char *env = std::getenv("JPWABC_SELFTEST")) {
        if (env[0] == '1') {
            const bool ok = RunJpwabcSelfTests();
            if (!ok) {
                LogError("JPWABC selftest: failed - aborting import");
                return false;
            }
        }
    }
    std::string normalized;
    if (!this->Preprocess(data, normalized, m_lineMap)) {
        return false;
    }

    std::vector<std::string> normalizedLines;
    {
        std::istringstream splitStream(normalized);
        std::string splitLine;
        while (std::getline(splitStream, splitLine)) {
            normalizedLines.push_back(std::move(splitLine));
        }
    }

    if (!this->ScanSections(normalizedLines, m_sections)) {
        return false;
    }

    if (!this->BuildIntermediateRepresentation(normalizedLines, m_sections, m_parsedDocument)) {
        return false;
    }

    m_parsedDocument.m_options.clear();
    if (m_parseLog) LogInfo("JPWABC import: .Options parse is disabled");

    if (!this->ParseFontsSection(m_parsedDocument)) {
        LogWarning("JPWABC import: .Fonts parse failed and will be ignored");
        m_parsedDocument.m_fonts.clear();
    }

    if (!this->ParseTitleSection(m_parsedDocument)) {
        return false;
    }

    if (!this->ParseAttachmentsSection(m_parsedDocument)) {
        return false;
    }

    if (!this->ParseWordsSection(m_parsedDocument)) {
        return false;
    }

    m_parsedDocument.m_pageSymbols.clear();
    if (m_parseLog) LogInfo("JPWABC import: .Page parse is disabled");

    if (!this->ParseVoiceSection(m_parsedDocument)) {
        return false;
    }

    if (!this->BuildVoiceChunkIndex(m_parsedDocument)) {
        return false;
    }

    // M3：BarlineScanner（最长匹配 + 语法岛跳过），作为边界快照独立产出
    if (!this->ScanBarlineBoundaries(m_parsedDocument)) {
        return false;
    }

    // M4：MeasurePartitioner（仅基于边界构建 MeasureGraph）
    if (!this->BuildMeasureGraph(m_parsedDocument)) {
        return false;
    }

    if (!this->ParseVoiceEvents(m_parsedDocument)) {
        return false;
    }

    if (!this->BuildVoiceElementIndex(m_parsedDocument)) {
        return false;
    }

    if (!this->ResolveAttachmentBindingsByElementIndex(m_parsedDocument)) {
        return false;
    }

    // M1：建立时值统一解析层，产出 ResolvedEvent（暂不影响后续流程）。
    if (!this->ResolveDurations(m_parsedDocument)) {
        return false;
    }

    // M2：小节守恒审计（不阻断流程，仅记录诊断）
    this->MeasureDurationAudit(m_parsedDocument);

    // M5：Ending 锚点区间化（不阻断流程，仅记录区间与诊断）
    this->BuildEndingRanges(m_parsedDocument);

    // M6：Beam 规划后置化（不阻断流程，仅记录分组）
    this->PlanBeams(m_parsedDocument);

    // M7：小节线归属落盘（以 MeasureGraph 为准）
    this->AssignBarlineOwnership(m_parsedDocument);

    // 通过环境变量启用纯语义导出（默认关闭）
    if (const char *env = std::getenv("JPWABC_SEMANTIC_EXPORT")) {
        if (env[0] == '1') {
            m_useSemanticExport = true;
        }
    }

    if (!this->ValidateCrossSectionSemantics(m_parsedDocument)) {
        return false;
    }

    if (m_useSemanticExport) {
        if (!this->BuildDocFromSemanticGraph()) {
            return false;
        }
    }
    else {
        if (!this->BuildMinimalDoc()) {
            return false;
        }
    }

    return true;
}

bool JPWABCInput::Preprocess(const std::string &data, std::string &output, std::vector<int> &lineMap)
{
    // 第一阶段：统一换行为 LF，降低后续逐行解析复杂度。
    std::string normalized;
    normalized.reserve(data.size());

    for (size_t i = 0; i < data.size(); ++i) {
        const char ch = data.at(i);
        if (ch == '\r') {
            if (i + 1 < data.size() && data.at(i + 1) == '\n') {
                ++i;
            }
            normalized.push_back('\n');
        }
        else {
            normalized.push_back(ch);
        }
    }

    // 第二阶段：剔除行注释与块注释；保留换行以维持行号可追踪性。
    output.clear();
    output.reserve(normalized.size());

    bool inBlockComment = false;

    for (size_t i = 0; i < normalized.size(); ++i) {
        const char current = normalized.at(i);
        const char next = (i + 1 < normalized.size()) ? normalized.at(i + 1) : '\0';

        if (inBlockComment) {
            if (current == '*' && next == '/') {
                inBlockComment = false;
                ++i;
                continue;
            }
            if (current == '\n') {
                output.push_back('\n');
            }
            continue;
        }

        if (current == '/' && next == '*') {
            inBlockComment = true;
            ++i;
            continue;
        }

        output.push_back(current);
    }

    if (inBlockComment) {
        LogError("JPWABC import: unterminated block comment");
        return false;
    }

    const int lineCount = std::max(1, static_cast<int>(std::count(output.begin(), output.end(), '\n')) + 1);
    lineMap.resize(lineCount);
    std::iota(lineMap.begin(), lineMap.end(), 1);

    return true;
}

bool JPWABCInput::ScanSections(const std::vector<std::string> &lines, std::vector<SectionInfo> &sections)
{
    // 扫描节声明并做结构约束：节名合法、不可重复、顺序正确、必选节存在。
    sections.clear();

    static const std::vector<std::string> sectionOrder
        = { "Options", "Fonts", "Title", "Voice", "Words", "Attachments", "Page" };
    std::unordered_map<std::string, int> sectionIndex;
    for (size_t i = 0; i < sectionOrder.size(); ++i) {
        sectionIndex.emplace(sectionOrder.at(i), static_cast<int>(i));
    }

    const std::unordered_set<std::string> requiredSections = { "Voice" };
    const std::regex anySectionRegex("^\\.(\\w+)\\s*$");
    std::unordered_set<std::string> seen;

    int lineNo = 0;
    for (const std::string &line : lines) {
        ++lineNo;

        std::smatch match;
        if (std::regex_match(line, match, anySectionRegex)) {
            const std::string sectionName = match.str(1);
            if (!sectionIndex.contains(sectionName)) {
                LogError("JPWABC import: unknown section .%s (line %d)", sectionName.c_str(), lineNo);
                return false;
            }
            if (seen.contains(sectionName)) {
                LogError("JPWABC import: duplicated section .%s (line %d)", sectionName.c_str(), lineNo);
                return false;
            }
            seen.insert(sectionName);

            SectionInfo section;
            section.m_name = sectionName;
            section.m_startLine = lineNo;
            sections.push_back(section);
        }
        else if (!line.empty() && line.at(0) == '.') {
            LogError("JPWABC import: invalid section declaration at line %d", lineNo);
            return false;
        }
    }

    if (sections.empty()) {
        LogError("JPWABC import: no sections found");
        return false;
    }

    const int totalLines = lineNo;
    for (size_t i = 0; i < sections.size(); ++i) {
        sections.at(i).m_endLine = (i + 1 < sections.size()) ? sections.at(i + 1).m_startLine - 1 : totalLines;
    }

    int lastOrder = -1;
    for (const SectionInfo &section : sections) {
        const int currentOrder = sectionIndex.at(section.m_name);
        if (currentOrder < lastOrder) {
            LogError("JPWABC import: section order is invalid at .%s (line %d)", section.m_name.c_str(),
                section.m_startLine);
            return false;
        }
        lastOrder = currentOrder;
    }

    for (const std::string &requiredSection : requiredSections) {
        if (!seen.contains(requiredSection)) {
            LogError("JPWABC import: missing required .%s section", requiredSection.c_str());
            return false;
        }
    }

    for (const std::string &sectionName : sectionOrder) {
        if (!seen.contains(sectionName) && !requiredSections.contains(sectionName)) {
            LogWarning("JPWABC import: optional .%s section is missing", sectionName.c_str());
        }
    }

    for (const SectionInfo &section : sections) {
        if (m_parseLog) LogInfo("JPWABC import: section .%s lines %d-%d", section.m_name.c_str(), section.m_startLine,
            section.m_endLine);
    }

    return true;
}

bool JPWABCInput::BuildIntermediateRepresentation(
    const std::vector<std::string> &lines, const std::vector<SectionInfo> &sections, ParsedDocument &parsedDocument)
{
    // 基于节范围收集 raw/nonEmpty 行，形成后续各节解析共享的 IR 基座。
    parsedDocument.m_sections.clear();
    parsedDocument.m_options.clear();
    parsedDocument.m_fonts.clear();
    parsedDocument.m_titles.clear();
    parsedDocument.m_wordsBlocks.clear();
    parsedDocument.m_attachments.clear();
    parsedDocument.m_pageSymbols.clear();
    parsedDocument.m_voiceLines.clear();
    parsedDocument.m_voiceEvents.clear();
    parsedDocument.m_overlaySegments.clear();
    parsedDocument.m_attachmentBindings.clear();
    parsedDocument.m_diagnostics.clear();

    for (const SectionInfo &sectionInfo : sections) {
        SectionBlock sectionBlock;
        sectionBlock.m_name = sectionInfo.m_name;
        sectionBlock.m_startLine = sectionInfo.m_startLine;
        sectionBlock.m_endLine = sectionInfo.m_endLine;

        if (sectionInfo.m_startLine <= sectionInfo.m_endLine) {
            for (int lineNo = sectionInfo.m_startLine + 1; lineNo <= sectionInfo.m_endLine; ++lineNo) {
                if (lineNo <= 0 || lineNo > static_cast<int>(lines.size())) {
                    continue;
                }
                const std::string &rawLine = lines.at(lineNo - 1);
                sectionBlock.m_rawLines.push_back(rawLine);
                const std::string trimmed = TrimCopy(rawLine);
                if (!trimmed.empty()) {
                    sectionBlock.m_nonEmptyLines.push_back(trimmed);
                }
            }
        }

        parsedDocument.m_sections[sectionInfo.m_name] = sectionBlock;
    }

    const auto voiceIter = parsedDocument.m_sections.find("Voice");
    if (voiceIter == parsedDocument.m_sections.end()) {
        LogError("JPWABC import: IR missing Voice section");
        return false;
    }
    if (voiceIter->second.m_nonEmptyLines.empty()) {
        LogError("JPWABC import: Voice section is empty");
        return false;
    }

    for (const auto &entry : parsedDocument.m_sections) {
        const SectionBlock &section = entry.second;
        if (m_parseLog) LogInfo("JPWABC IR: .%s raw=%zu nonEmpty=%zu", section.m_name.c_str(), section.m_rawLines.size(),
            section.m_nonEmptyLines.size());
    }

    return true;
}

bool JPWABCInput::ParseOptionsSection(ParsedDocument &parsedDocument)
{
    // Options 为强约束配置：键值数量、类型、范围均在此阶段校验。
    const auto sectionIter = parsedDocument.m_sections.find("Options");
    if (sectionIter == parsedDocument.m_sections.end()) {
        LogWarning("JPWABC import: Options section is missing, use defaults");
        return true;
    }

    struct OptionRule {
        enum class ValueType { Integer, Float, Enum };
        struct FieldRule {
            ValueType m_type;
            bool m_hasRange = false;
            double m_min = 0.0;
            double m_max = 0.0;
            std::unordered_set<std::string> m_enumValues;
        };
        int m_valueCount = 0;
        std::vector<FieldRule> m_fields;
    };

    // 关键参数规则表：集中定义每个 Option 的字段个数、类型与可选范围。
    static const std::unordered_map<std::string, OptionRule> optionRules = {
        { "Digit",
            OptionRule { 3,
                { { OptionRule::ValueType::Integer, true, 0.0, 3.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} } } } },
        { "Paper",
            OptionRule { 6,
                { { OptionRule::ValueType::Float, false, 0.0, 0.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} } } } },
        { "HorzSpacing_AW",
            OptionRule { 3,
                { { OptionRule::ValueType::Enum, false, 0.0, 0.0, { "4th", "8th", "16th" } },
                    { OptionRule::ValueType::Float, true, 1.0, 5.0, {} },
                    { OptionRule::ValueType::Float, true, 0.0, 1.0, {} } } } },
        { "HorzSpacing_Gap",
            OptionRule { 5,
                { { OptionRule::ValueType::Float, false, 0.0, 0.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} } } } },
        { "VertSpacing",
            OptionRule { 4,
                { { OptionRule::ValueType::Float, false, 0.0, 0.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} } } } },
        { "Arc",
            OptionRule { 5,
                { { OptionRule::ValueType::Integer, true, 0.0, 3.0, {} },
                    { OptionRule::ValueType::Integer, true, 0.0, 4.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} } } } },
        { "Accomp", OptionRule { 1, { { OptionRule::ValueType::Enum, false, 0.0, 0.0, { "SubStyleNormal" } } } } },
        { "MaxFitFactor",
            OptionRule { 2,
                { { OptionRule::ValueType::Float, false, 0.0, 0.0, {} },
                    { OptionRule::ValueType::Float, false, 0.0, 0.0, {} } } } },
    };

    const SectionBlock &optionsSection = sectionIter->second;
    static const std::regex lineRegex("^([A-Za-z_][A-Za-z0-9_]*)\\s*=\\s*(.*)$");

    for (size_t i = 0; i < optionsSection.m_rawLines.size(); ++i) {
        const std::string rawLine = TrimCopy(optionsSection.m_rawLines.at(i));
        if (rawLine.empty()) {
            continue;
        }

        std::smatch match;
        const int lineNo = optionsSection.m_startLine + static_cast<int>(i) + 1;
        if (!std::regex_match(rawLine, match, lineRegex)) {
            LogError("JPWABC import: invalid Options line at %d: %s", lineNo, rawLine.c_str());
            return false;
        }

        ParsedDocument::ParsedOption option;
        option.m_name = match.str(1);
        option.m_values = SplitCsvValues(match.str(2));
        option.m_lineNo = lineNo;

        if (parsedDocument.m_options.contains(option.m_name)) {
            LogError("JPWABC import: duplicated Options key '%s' at line %d", option.m_name.c_str(), lineNo);
            return false;
        }

        if (std::find(option.m_values.begin(), option.m_values.end(), "") != option.m_values.end()) {
            LogError("JPWABC import: empty Options value for '%s' at line %d", option.m_name.c_str(), lineNo);
            return false;
        }

        const auto ruleIter = optionRules.find(option.m_name);
        if (ruleIter == optionRules.end()) {
            LogWarning("JPWABC import: unknown Options key '%s' at line %d", option.m_name.c_str(), lineNo);
            parsedDocument.m_options[option.m_name] = option;
            continue;
        }

        const OptionRule &rule = ruleIter->second;
        if (static_cast<int>(option.m_values.size()) != rule.m_valueCount) {
            LogError("JPWABC import: Options '%s' expects %d values, got %zu at line %d", option.m_name.c_str(),
                rule.m_valueCount, option.m_values.size(), lineNo);
            return false;
        }

        for (size_t idx = 0; idx < rule.m_fields.size(); ++idx) {
            const OptionRule::FieldRule &fieldRule = rule.m_fields.at(idx);
            const std::string &fieldValue = option.m_values.at(idx);
            if (fieldRule.m_type == OptionRule::ValueType::Integer) {
                int parsedValue = 0;
                if (!ParseIntStrict(fieldValue, parsedValue)) {
                    LogError("JPWABC import: Options '%s' value %zu is not integer at line %d",
                        option.m_name.c_str(), idx + 1, lineNo);
                    return false;
                }
                if (fieldRule.m_hasRange
                    && ((parsedValue < fieldRule.m_min) || (parsedValue > fieldRule.m_max))) {
                    LogError("JPWABC import: Options '%s' value %zu out of range [%.2f, %.2f] at line %d",
                        option.m_name.c_str(), idx + 1, fieldRule.m_min, fieldRule.m_max, lineNo);
                    return false;
                }
            }
            else if (fieldRule.m_type == OptionRule::ValueType::Float) {
                double parsedValue = 0.0;
                if (!ParseDoubleStrict(fieldValue, parsedValue)) {
                    LogError("JPWABC import: Options '%s' value %zu is not float at line %d", option.m_name.c_str(),
                        idx + 1, lineNo);
                    return false;
                }
                if (fieldRule.m_hasRange
                    && ((parsedValue < fieldRule.m_min) || (parsedValue > fieldRule.m_max))) {
                    LogError("JPWABC import: Options '%s' value %zu out of range [%.2f, %.2f] at line %d",
                        option.m_name.c_str(), idx + 1, fieldRule.m_min, fieldRule.m_max, lineNo);
                    return false;
                }
            }
            else {
                if (!fieldRule.m_enumValues.contains(fieldValue)) {
                    LogError("JPWABC import: Options '%s' value %zu invalid enum '%s' at line %d",
                        option.m_name.c_str(), idx + 1, fieldValue.c_str(), lineNo);
                    return false;
                }
            }
        }

        parsedDocument.m_options[option.m_name] = option;
    }

    if (m_parseLog) LogInfo("JPWABC import: parsed %zu Options entries", parsedDocument.m_options.size());

    return true;
}

bool JPWABCInput::ParseFontsSection(ParsedDocument &parsedDocument)
{
    // Fonts 解析结果直接影响标题/歌词/注释等文本元素的呈现样式。
    const auto sectionIter = parsedDocument.m_sections.find("Fonts");
    if (sectionIter == parsedDocument.m_sections.end()) {
        LogWarning("JPWABC import: Fonts section is missing, use defaults");
        return true;
    }

    static const std::unordered_set<std::string> knownFontUsages = { "Default", "Intro", "Title", "SubTitle",
        "SubTitle2", "WordsByAndMusicBy", "KeyAndMeters", "Expression", "Lyric", "LyricPrefix", "LyricVerseIndex",
        "DrumPitch", "AuxInfo", "Text", "FangZi", "AttachText1", "AttachText2", "AttachText3", "AttachText4",
        "LyricExtra1", "LyricExtra2", "LyricChenCi", "PartName", "Memo1", "Memo2", "Memo3", "Memo4", "WaterMark",
        "PageNumber" };

    const SectionBlock &fontsSection = sectionIter->second;
    static const std::regex lineRegex("^([A-Za-z_][A-Za-z0-9_]*)\\s*=\\s*(.*)$");

    for (size_t i = 0; i < fontsSection.m_rawLines.size(); ++i) {
        const std::string rawLine = TrimCopy(fontsSection.m_rawLines.at(i));
        if (rawLine.empty()) {
            continue;
        }

        const int lineNo = fontsSection.m_startLine + static_cast<int>(i) + 1;
        std::smatch match;
        if (!std::regex_match(rawLine, match, lineRegex)) {
            LogError("JPWABC import: invalid Fonts line at %d: %s", lineNo, rawLine.c_str());
            return false;
        }

        ParsedDocument::ParsedFont font;
        font.m_usage = match.str(1);
        font.m_lineNo = lineNo;

        if (parsedDocument.m_fonts.contains(font.m_usage)) {
            LogError("JPWABC import: duplicated Fonts usage '%s' at line %d", font.m_usage.c_str(), lineNo);
            return false;
        }

        std::vector<std::string> values = SplitCsvValues(match.str(2));
        if (values.size() < 2 || values.size() > 3) {
            LogError("JPWABC import: Fonts '%s' expects 2 or 3 values, got %zu at line %d", font.m_usage.c_str(),
                values.size(), lineNo);
            return false;
        }
        if (std::find(values.begin(), values.end(), "") != values.end()) {
            LogError("JPWABC import: empty Fonts value for '%s' at line %d", font.m_usage.c_str(), lineNo);
            return false;
        }

        font.m_family = values.at(0);
        if (font.m_family.empty()) {
            LogError("JPWABC import: empty font family for '%s' at line %d", font.m_usage.c_str(), lineNo);
            return false;
        }

        if (!ParseDoubleStrict(values.at(1), font.m_size)) {
            LogError("JPWABC import: Fonts '%s' size is not float at line %d", font.m_usage.c_str(), lineNo);
            return false;
        }
        if (font.m_size <= 0.0) {
            LogError("JPWABC import: Fonts '%s' size must be positive at line %d", font.m_usage.c_str(), lineNo);
            return false;
        }

        if (values.size() == 3) {
            if (!ParseFontStyleSet(values.at(2), font.m_bold, font.m_italic, font.m_underline)) {
                LogError("JPWABC import: Fonts '%s' style set is invalid at line %d", font.m_usage.c_str(), lineNo);
                return false;
            }
        }

        if (!knownFontUsages.contains(font.m_usage)) {
            LogWarning("JPWABC import: unknown Fonts usage '%s' at line %d", font.m_usage.c_str(), lineNo);
        }

        parsedDocument.m_fonts[font.m_usage] = font;
    }

    if (m_parseLog) LogInfo("JPWABC import: parsed %zu Fonts entries", parsedDocument.m_fonts.size());

    return true;
}

bool JPWABCInput::ParseTitleSection(ParsedDocument &parsedDocument)
{
    // Title 负责文档抬头元数据，LinePos 会在此处做数值化和长度校验。
    const auto sectionIter = parsedDocument.m_sections.find("Title");
    if (sectionIter == parsedDocument.m_sections.end()) {
        LogWarning("JPWABC import: Title section is missing");
        return true;
    }

    static const std::unordered_set<std::string> knownTitleElements
        = { "Intro", "Title", "SubTitle", "SubTitle2", "KeyAndMeters", "WordsByAndMusicBy", "Expression",
              "LinePos" };

    const SectionBlock &titleSection = sectionIter->second;
    static const std::regex lineRegex("^([A-Za-z_][A-Za-z0-9_]*)\\s*=\\s*(.*)$");

    for (size_t i = 0; i < titleSection.m_rawLines.size(); ++i) {
        const std::string rawLine = TrimCopy(titleSection.m_rawLines.at(i));
        if (rawLine.empty()) {
            continue;
        }

        const int lineNo = titleSection.m_startLine + static_cast<int>(i) + 1;
        std::smatch match;
        if (!std::regex_match(rawLine, match, lineRegex)) {
            LogError("JPWABC import: invalid Title line at %d: %s", lineNo, rawLine.c_str());
            return false;
        }

        ParsedDocument::ParsedTitle title;
        title.m_name = match.str(1);
        title.m_lineNo = lineNo;
        title.m_text = TrimCopy(match.str(2));
        if (title.m_name == "Title") {
            // 兼容 Title={...}，导出前统一去掉最外层花括号。
            title.m_text = StripOptionalOuterBraces(title.m_text);
        }

        if (parsedDocument.m_titles.contains(title.m_name)) {
            LogError("JPWABC import: duplicated Title element '%s' at line %d", title.m_name.c_str(), lineNo);
            return false;
        }

        if (title.m_name == "LinePos") {
            std::vector<std::string> values = SplitCsvValues(title.m_text);
            if (values.empty()) {
                LogError("JPWABC import: Title LinePos is empty at line %d", lineNo);
                return false;
            }
            if (values.size() != 7) {
                LogError("JPWABC import: Title LinePos expects 7 values, got %zu at line %d", values.size(), lineNo);
                return false;
            }
            for (const std::string &value : values) {
                double number = 0.0;
                if (!ParseDoubleStrict(value, number)) {
                    LogError("JPWABC import: Title LinePos has non-float value '%s' at line %d", value.c_str(),
                        lineNo);
                    return false;
                }
                title.m_numbers.push_back(number);
            }
        }
        else {
            if (title.m_text.empty() && title.m_name != "Expression" && title.m_name != "SubTitle2") {
                LogWarning("JPWABC import: Title element '%s' is empty at line %d", title.m_name.c_str(), lineNo);
            }
            if (title.m_name == "KeyAndMeters" && ContainsUnsupportedFreeMeterInKeyAndMeters(title.m_text)) {
                LogError("JPWABC import: unsupported free meter 0/x in KeyAndMeters at line %d", lineNo);
                return false;
            }
        }

        if (!knownTitleElements.contains(title.m_name)) {
            LogWarning("JPWABC import: unknown Title element '%s' at line %d", title.m_name.c_str(), lineNo);
        }

        parsedDocument.m_titles[title.m_name] = title;
    }

    if (!parsedDocument.m_titles.contains("Title")) {
        LogError("JPWABC import: missing required Title element 'Title'");
        return false;
    }
    if (!parsedDocument.m_titles.contains("KeyAndMeters")) {
        LogError("JPWABC import: missing required Title element 'KeyAndMeters'");
        return false;
    }
    if (!parsedDocument.m_titles.contains("LinePos")) {
        LogWarning("JPWABC import: missing Title element 'LinePos'");
    }

    if (m_parseLog) LogInfo("JPWABC import: parsed %zu Title entries", parsedDocument.m_titles.size());
    return true;
}

bool JPWABCInput::ParseWordsSection(ParsedDocument &parsedDocument)
{
    auto logWordsError = [](const char *rule, int lineNo, const std::string &message) {
        LogError("JPWABC Words error: rule=%s line=%d detail=%s", rule, lineNo, message.c_str());
    };
    auto logWordsWarning = [](const char *rule, int lineNo, const std::string &message) {
        LogWarning("JPWABC Words warning: rule=%s line=%d detail=%s", rule, lineNo, message.c_str());
    };
    const auto sectionIter = parsedDocument.m_sections.find("Words");
    if (sectionIter == parsedDocument.m_sections.end()) {
        logWordsWarning("section_missing", 0, "section is missing");
        return true;
    }

    const SectionBlock &wordsSection = sectionIter->second;
    static const std::regex headerRegex(
        "^W([0-9]+)(?:-([0-9]+))?(\\(([^)]*)\\))?@([0-9]+),([0-9]+)(\\(([^)]*)\\))?:(.*)$");

    ParsedDocument::ParsedWordsBlock currentBlock;
    bool hasCurrentBlock = false;

    auto finalizeCurrentBlock = [&]() -> bool {
        if (!hasCurrentBlock) {
            return true;
        }
        if (currentBlock.m_lyricLines.empty()) {
            logWordsError("empty_block", currentBlock.m_prefixLineNo, "block has no lyric lines");
            return false;
        }
        parsedDocument.m_wordsBlocks.push_back(currentBlock);
        hasCurrentBlock = false;
        currentBlock = ParsedDocument::ParsedWordsBlock();
        return true;
    };

    for (size_t i = 0; i < wordsSection.m_rawLines.size(); ++i) {
        const std::string rawLine = TrimCopy(wordsSection.m_rawLines.at(i));
        if (rawLine.empty()) {
            continue;
        }

        const int lineNo = wordsSection.m_startLine + static_cast<int>(i) + 1;
        std::smatch headerMatch;
        if (std::regex_match(rawLine, headerMatch, headerRegex)) {
            if (!finalizeCurrentBlock()) {
                return false;
            }

            ParsedDocument::ParsedWordsBlock block;
            block.m_prefixLineNo = lineNo;
            block.m_verseIndex = std::stoi(headerMatch.str(1));
            const std::string verseEndGroup = headerMatch.str(2);
            if (!verseEndGroup.empty()) {
                block.m_hasVerseRange = true;
                block.m_verseEndIndex = std::stoi(verseEndGroup);
                if (block.m_verseEndIndex < block.m_verseIndex) {
                    logWordsError("verse_range_invalid", lineNo, "verse range end must be >= start");
                    return false;
                }
            }
            block.m_startMeasure = std::stoi(headerMatch.str(5));
            block.m_startNote = std::stoi(headerMatch.str(6));

            if (block.m_startMeasure <= 0 || block.m_startNote <= 0) {
                logWordsError("anchor_invalid", lineNo, "anchor measure and note must be positive");
                return false;
            }

            const std::string styleGroup = headerMatch.str(4);
            const bool hasLegacySuffixStyle = !headerMatch.str(7).empty();
            if (!styleGroup.empty() && !hasLegacySuffixStyle) {
                std::vector<std::string> styleValues = SplitCsvValues(styleGroup);
                if (styleValues.size() == 1) {
                    bool showVerseIndex = false;
                    if (!ParseBoolStrict(styleValues.at(0), showVerseIndex)) {
                        logWordsError("style_bool_invalid", lineNo, "style bool value invalid");
                        return false;
                    }
                    block.m_hasWordStyle = true;
                    block.m_showVerseIndex = showVerseIndex;
                }
                else if (styleValues.size() == 3) {
                    bool showVerseIndex = false;
                    bool enableExtraSpacing = false;
                    if (!ParseBoolStrict(styleValues.at(0), showVerseIndex)
                        || !ParseBoolStrict(styleValues.at(1), enableExtraSpacing)) {
                        logWordsError("style_bool_invalid", lineNo, "style bool value invalid");
                        return false;
                    }
                    double spacing = 0.0;
                    if (!ParseDoubleStrict(styleValues.at(2), spacing)) {
                        logWordsError("style_spacing_invalid", lineNo, "style spacing is not float");
                        return false;
                    }
                    block.m_hasWordStyle = true;
                    block.m_showVerseIndex = showVerseIndex;
                    block.m_enableExtraSpacing = enableExtraSpacing;
                    block.m_extraSpacingFactor = spacing;
                }
                else {
                    logWordsError("style_arity_invalid", lineNo, "style expects 1 or 3 values");
                    return false;
                }
            }

            currentBlock = block;
            hasCurrentBlock = true;
            // 兼容旧格式：Wn@m,k(...):，该位置样式参数统一忽略，仅保留锚点与歌词正文。
            const std::string inlineLyric = TrimCopy(headerMatch.str(9));
            if (!inlineLyric.empty()) {
                std::vector<std::string> lyricUnits;
                if (!SplitWordsLyricUnits(inlineLyric, lyricUnits)) {
                    logWordsError("quote_unclosed", lineNo, "lyric line has unclosed quote");
                    return false;
                }
                currentBlock.m_lyricLines.push_back(inlineLyric);
                currentBlock.m_lyricUnits.push_back(lyricUnits);
            }
            continue;
        }

        if (!hasCurrentBlock) {
            logWordsError("orphan_lyric", lineNo, "orphan lyric line");
            return false;
        }

        std::vector<std::string> lyricUnits;
        if (!SplitWordsLyricUnits(rawLine, lyricUnits)) {
            logWordsError("quote_unclosed", lineNo, "lyric line has unclosed quote");
            return false;
        }
        currentBlock.m_lyricLines.push_back(rawLine);
        currentBlock.m_lyricUnits.push_back(lyricUnits);
    }

    if (!finalizeCurrentBlock()) {
        return false;
    }

    if (parsedDocument.m_wordsBlocks.empty()) {
        logWordsWarning("empty_section", wordsSection.m_startLine + 1, "section has no lyric blocks");
        return true;
    }

    size_t totalLyricLines = 0;
    size_t totalLyricUnits = 0;
    for (const auto &block : parsedDocument.m_wordsBlocks) {
        totalLyricLines += block.m_lyricLines.size();
        for (const auto &units : block.m_lyricUnits) {
            totalLyricUnits += units.size();
        }
    }
    const int firstBlockLine = parsedDocument.m_wordsBlocks.empty() ? 0 : parsedDocument.m_wordsBlocks.front().m_prefixLineNo;
    if (m_parseLog) LogInfo("JPWABC Words info: rule=summary line=%d blocks=%zu lyric_lines=%zu lyric_units=%zu",
        firstBlockLine, parsedDocument.m_wordsBlocks.size(), totalLyricLines, totalLyricUnits);

    return true;
}

bool JPWABCInput::ParseAttachmentsSection(ParsedDocument &parsedDocument)
{
    // Attachments 支持三类锚点：小节+音符、小节线、全局序号。
    const auto sectionIter = parsedDocument.m_sections.find("Attachments");
    if (sectionIter == parsedDocument.m_sections.end()) {
        LogWarning("JPWABC import: Attachments section is missing");
        return true;
    }

    const SectionBlock &attachmentsSection = sectionIter->second;
    static const std::regex lineRegex(
        "^([A-Za-z_][A-Za-z0-9_]*)@([^()]+)\\(\\s*([-+]?[0-9]*\\.?[0-9]+)\\s*,\\s*([-+]?[0-9]*\\.?[0-9]+)\\s*\\)\\s*=\\s*(.*)$");
    static const std::regex anchorMeasureNoteRegex("^([0-9]+)\\s*,\\s*([0-9]+)$");
    static const std::regex anchorMeasureSuffixLettersRegex("^([0-9]+)\\s*([A-Za-z]+)$");
    static const std::regex anchorGlobalRegex("^@\\s*([0-9]+)$");
    const bool ignoreBranchAttachments = IsBranchAttachmentIgnoreMode();

    for (size_t i = 0; i < attachmentsSection.m_rawLines.size(); ++i) {
        const std::string rawLine = TrimCopy(attachmentsSection.m_rawLines.at(i));
        if (rawLine.empty()) {
            continue;
        }

        const int lineNo = attachmentsSection.m_startLine + static_cast<int>(i) + 1;
        std::smatch match;
        if (!std::regex_match(rawLine, match, lineRegex)) {
            LogError("JPWABC import: invalid Attachments line at %d: %s", lineNo, rawLine.c_str());
            return false;
        }

        ParsedDocument::ParsedAttachment attachment;
        attachment.m_type = match.str(1);
        attachment.m_anchorToken = TrimCopy(match.str(2));
        attachment.m_lineNo = lineNo;

        if (!ParseDoubleStrict(match.str(3), attachment.m_offsetX)
            || !ParseDoubleStrict(match.str(4), attachment.m_offsetY)) {
            LogError("JPWABC import: invalid Attachments offset at line %d", lineNo);
            return false;
        }

        std::smatch anchorMatch;
        if (std::regex_match(attachment.m_anchorToken, anchorMatch, anchorMeasureNoteRegex)) {
            attachment.m_measure = std::stoi(anchorMatch.str(1));
            attachment.m_note = std::stoi(anchorMatch.str(2));
            if (attachment.m_measure <= 0 || attachment.m_note <= 0) {
                LogError("JPWABC import: Attachments anchor must be positive at line %d", lineNo);
                return false;
            }
        }
        else if (std::regex_match(attachment.m_anchorToken, anchorMatch, anchorMeasureSuffixLettersRegex)) {
            LogWarning("JPWABC import: Attachments anchor with suffix letters is ignored at line %d: %s", lineNo,
                attachment.m_anchorToken.c_str());
            continue;
        }
        else if (std::regex_match(attachment.m_anchorToken, anchorMatch, anchorGlobalRegex)) {
            attachment.m_globalIndex = std::stoi(anchorMatch.str(1));
            if (attachment.m_globalIndex <= 0) {
                LogError("JPWABC import: Attachments global anchor must be positive at line %d", lineNo);
                return false;
            }
        }
        else {
            LogError("JPWABC import: unsupported Attachments anchor '%s' at line %d", attachment.m_anchorToken.c_str(),
                lineNo);
            return false;
        }

        const std::string rhs = TrimCopy(match.str(5));
        if (rhs.empty()) {
            LogError("JPWABC import: empty Attachments value at line %d", lineNo);
            return false;
        }
        attachment.m_values = SplitTopLevelCsv(rhs);
        if (attachment.m_values.empty()) {
            LogError("JPWABC import: empty Attachments value at line %d", lineNo);
            return false;
        }
        if (std::find(attachment.m_values.begin(), attachment.m_values.end(), "") != attachment.m_values.end()) {
            LogError("JPWABC import: invalid Attachments value list at line %d", lineNo);
            return false;
        }
        if (attachment.m_type == "Text" && attachment.m_values.size() >= 2
            && IsIgnoredTextControlPayload(attachment.m_values.at(1))) {
            LogWarning("JPWABC import: Text Attachments control payload is ignored at line %d", lineNo);
            continue;
        }
        if (attachment.m_type == "Branch") {
            if (ignoreBranchAttachments) {
                LogWarning("JPWABC import: Branch Attachments is ignored at line %d", lineNo);
                continue;
            }
            LogError("JPWABC import: Branch Attachments is not supported yet at line %d", lineNo);
            return false;
        }
        if (attachment.m_type == "Brace") {
            LogError("检测到曲谱中可能是多声部曲子，暂时不支持");
            return false;
        }
        if (attachment.m_type == "FangZi") {
            LogWarning("JPWABC import: FangZi Attachments is ignored at line %d", lineNo);
            continue;
        }
        if (attachment.m_type == "Arc") {
            LogWarning("JPWABC import: Arc Attachments is ignored at line %d", lineNo);
            continue;
        }
        if (!ValidateAttachmentsValues(attachment.m_type, attachment.m_values, lineNo)) {
            LogError("JPWABC import: invalid %s Attachments payload at line %d", attachment.m_type.c_str(), lineNo);
            return false;
        }

        parsedDocument.m_attachments.push_back(attachment);
    }

    if (m_parseLog) LogInfo("JPWABC import: parsed %zu Attachments entries", parsedDocument.m_attachments.size());
    return true;
}

bool JPWABCInput::ParsePageSection(ParsedDocument &parsedDocument)
{
    // Page 解析页面级对象（当前重点支持 Memo），并做参数合法性校验。
    const auto sectionIter = parsedDocument.m_sections.find("Page");
    if (sectionIter == parsedDocument.m_sections.end()) {
        LogWarning("JPWABC import: Page section is missing");
        return true;
    }

    const SectionBlock &pageSection = sectionIter->second;
    static const std::regex lineRegex("^([A-Za-z_][A-Za-z0-9_]*)@([0-9]+),([-+]?[0-9]*\\.?[0-9]+),([-+]?[0-9]*\\.?[0-9]+)\\s*=\\s*(.*)$");

    for (size_t i = 0; i < pageSection.m_rawLines.size(); ++i) {
        const std::string rawLine = TrimCopy(pageSection.m_rawLines.at(i));
        if (rawLine.empty()) {
            continue;
        }

        const int lineNo = pageSection.m_startLine + static_cast<int>(i) + 1;
        std::smatch match;
        if (!std::regex_match(rawLine, match, lineRegex)) {
            LogError("JPWABC import: invalid Page line at %d: %s", lineNo, rawLine.c_str());
            return false;
        }

        ParsedDocument::ParsedPageSymbol pageSymbol;
        pageSymbol.m_type = match.str(1);
        pageSymbol.m_lineNo = lineNo;
        pageSymbol.m_pageIndex = std::stoi(match.str(2));
        if (pageSymbol.m_pageIndex <= 0) {
            LogError("JPWABC import: Page index must be positive at line %d", lineNo);
            return false;
        }
        if (!ParseDoubleStrict(match.str(3), pageSymbol.m_pageX) || !ParseDoubleStrict(match.str(4), pageSymbol.m_pageY)) {
            LogError("JPWABC import: invalid Page coordinates at line %d", lineNo);
            return false;
        }

        const std::string rhs = TrimCopy(match.str(5));
        if (rhs.empty()) {
            LogError("JPWABC import: empty Page value at line %d", lineNo);
            return false;
        }
        pageSymbol.m_values = SplitTopLevelCsv(rhs);
        if (pageSymbol.m_values.empty() || std::find(pageSymbol.m_values.begin(), pageSymbol.m_values.end(), "") != pageSymbol.m_values.end()) {
            LogError("JPWABC import: invalid Page value list at line %d", lineNo);
            return false;
        }

        if (pageSymbol.m_type == "Memo") {
            if (pageSymbol.m_values.size() != 5) {
                LogError("JPWABC import: Memo expects 5 values at line %d", lineNo);
                return false;
            }
            double width = 0.0;
            if (!ParseDoubleStrict(pageSymbol.m_values.at(0), width) || width <= 0.0) {
                LogError("JPWABC import: Memo width invalid at line %d", lineNo);
                return false;
            }
            const std::string &alignType = pageSymbol.m_values.at(2);
            if ((alignType != "AlignLeft") && (alignType != "AlignCenter") && (alignType != "AlignRight")) {
                LogError("JPWABC import: Memo align type invalid at line %d", lineNo);
                return false;
            }
            bool withFrame = false;
            if (!ParseBoolStrict(pageSymbol.m_values.at(3), withFrame)) {
                LogError("JPWABC import: Memo frame flag invalid at line %d", lineNo);
                return false;
            }
        }
        else {
            LogWarning("JPWABC import: unknown Page symbol '%s' at line %d", pageSymbol.m_type.c_str(), lineNo);
        }

        parsedDocument.m_pageSymbols.push_back(pageSymbol);
    }

    if (m_parseLog) LogInfo("JPWABC import: parsed %zu Page entries", parsedDocument.m_pageSymbols.size());
    return true;
}

bool JPWABCInput::ParseVoiceSection(ParsedDocument &parsedDocument)
{
    // Voice 词法切分：将复杂文本拆成可事件化 token（小节线/反复/控制块/音符符号等）。
    parsedDocument.m_voiceLines.clear();
    parsedDocument.m_voiceChunks.clear();
    parsedDocument.m_indexedElements.clear();
    const auto sectionIter = parsedDocument.m_sections.find("Voice");
    if (sectionIter == parsedDocument.m_sections.end()) {
        LogError("JPWABC import: Voice section is missing");
        return false;
    }

    const SectionBlock &voiceSection = sectionIter->second;
    if (voiceSection.m_nonEmptyLines.empty()) {
        LogError("JPWABC import: Voice section is empty");
        return false;
    }

    for (size_t lineIndex = 0; lineIndex < voiceSection.m_rawLines.size(); ++lineIndex) {
        const std::string rawLine = PreprocessVoiceRawLine(voiceSection.m_rawLines.at(lineIndex));
        const std::string trimmed = TrimCopy(rawLine);
        if (trimmed.empty()) {
            continue;
        }
        const std::vector<bool> parenMask = BuildSameLineParenMask(rawLine);

        ParsedDocument::ParsedVoiceLine parsedLine;
        parsedLine.m_lineNo = voiceSection.m_startLine + static_cast<int>(lineIndex) + 1;
        int tokenIndexInLine = 0;

        size_t pos = 0;
        while (pos < rawLine.size()) {
            while (pos < rawLine.size() && std::isspace(static_cast<unsigned char>(rawLine.at(pos)))) {
                ++pos;
            }
            if (pos >= rawLine.size()) {
                break;
            }

            ParsedDocument::ParsedVoiceToken token;
            token.m_lineNo = parsedLine.m_lineNo;
            token.m_column = static_cast<int>(pos) + 1;
            const char ch = rawLine.at(pos);

            // 指令块：$(...)
            if (ch == '$' && (pos + 1 < rawLine.size()) && rawLine.at(pos + 1) == '(') {
                size_t end = pos + 1;
                if (!ParseBalancedToken(rawLine, pos + 1, '(', ')', end)) {
                    LogError("JPWABC import: Voice directive has unmatched parentheses at line %d, col %d",
                        token.m_lineNo, token.m_column);
                    return false;
                }
                token.m_kind = "directive";
                token.m_text = rawLine.substr(pos, end - pos);
                pos = end;
            }
            // 控制块：{...}，如 {C:0.5}
            else if (ch == '{') {
                size_t end = pos;
                if (!ParseBalancedToken(rawLine, pos, '{', '}', end)) {
                    LogError("JPWABC import: Voice control block has unmatched braces at line %d, col %d",
                        token.m_lineNo, token.m_column);
                    return false;
                }
                token.m_text = rawLine.substr(pos, end - pos);
                int tupletGroupSize = 0;
                if (ParseVoiceTupletStart(token.m_text, tupletGroupSize)) {
                    token.m_kind = "tuplet_start";
                }
                else {
                    std::string overlayType;
                    if (ParseVoiceOverlayType(token.m_text, overlayType)) {
                        token.m_kind = "overlay_segment";
                    }
                    else {
                        token.m_kind = "control_block";
                    }
                }
                pos = end;
            }
            // 左括号既可能是"连音前缀"，也可能是"普通分组块"。
            else if (ch == '(') {
                const bool notePrefix = (pos + 1 < rawLine.size())
                    && (rawLine.at(pos + 1) == '#' || rawLine.at(pos + 1) == 'b' || (rawLine.at(pos + 1) >= '1'
                        && rawLine.at(pos + 1) <= '7') || rawLine.at(pos + 1) == '0' || rawLine.at(pos + 1) == 'z'
                        || rawLine.at(pos + 1) == 'Z');
                if (notePrefix) {
                    size_t end = pos + 1;
                    while (end < rawLine.size()) {
                        const char next = rawLine.at(end);
                        if (std::isspace(static_cast<unsigned char>(next)) || next == '{' || next == '[' || next == '|'
                            || next == ':') {
                            break;
                        }
                        ++end;
                    }
                    token.m_kind = "symbol";
                    token.m_text = rawLine.substr(pos, end - pos);
                    pos = end;
                }
                else {
                    token.m_kind = "symbol";
                    token.m_text = "(";
                    ++pos;
                }
            }
            else {
                size_t consumed = 0;
                std::string barlineKind;
                std::string barlineText;
                if ((pos >= parenMask.size() || !parenMask[pos])
                    && TryConsumeVoiceBarlineToken(rawLine, pos, barlineKind, barlineText, consumed)) {
                    token.m_kind = barlineKind;
                    token.m_text = barlineText;
                    pos += consumed;
                }
                else if (ch == '[') {
                    size_t end = pos;
                    if (ParseBalancedToken(rawLine, pos, '[', ']', end)) {
                        const std::string candidate = rawLine.substr(pos, end - pos);
                        if (ParseVoiceChordBracketToken(candidate)) {
                            token.m_text = candidate;
                            token.m_kind = "symbol";
                            pos = end;
                        }
                        else {
                            bool isAfterGrace = false;
                            if (ParseVoiceGraceMarker(candidate, isAfterGrace)) {
                                token.m_text = candidate;
                                token.m_kind = isAfterGrace ? "grace_suffix" : "grace_prefix";
                                pos = end;
                            }
                            else {
                                token.m_text = "[";
                                token.m_kind = "marker";
                                ++pos;
                            }
                        }
                    }
                    else {
                        token.m_kind = "marker";
                        token.m_text = "[";
                        ++pos;
                    }
                }
                else if (ch == ']') {
                    token.m_kind = "marker";
                    token.m_text = "]";
                    ++pos;
                }
                else {
                    size_t end = pos + 1;
                    while (end < rawLine.size()) {
                        const unsigned char next = static_cast<unsigned char>(rawLine.at(end));
                        if (std::isspace(next) || next >= 0x80 || next == '{' || next == '(' || next == '['
                            || next == '|' || next == ':') {
                            break;
                        }
                        ++end;
                    }
                    token.m_kind = "symbol";
                    token.m_text = rawLine.substr(pos, end - pos);
                    pos = end;
                }
            }

            if (!token.m_text.empty()) {
                token.m_tokenIndex = ++tokenIndexInLine;
                parsedLine.m_tokens.push_back(token);
            }
        }

        if (!parsedLine.m_tokens.empty()) {
            parsedDocument.m_voiceLines.push_back(parsedLine);
        }
    }

    if (parsedDocument.m_voiceLines.empty()) {
        LogError("JPWABC import: Voice has no lexical tokens");
        return false;
    }

    size_t tokenCount = 0;
    for (const auto &line : parsedDocument.m_voiceLines) {
        tokenCount += line.m_tokens.size();
    }

    if (m_parseLog) LogInfo("JPWABC import: parsed Voice lines=%zu tokens=%zu", parsedDocument.m_voiceLines.size(), tokenCount);
    return true;
}

bool JPWABCInput::BuildVoiceChunkIndex(ParsedDocument &parsedDocument)
{
    parsedDocument.m_voiceChunks.clear();
    const auto sectionIter = parsedDocument.m_sections.find("Voice");
    if (sectionIter == parsedDocument.m_sections.end()) {
        LogDiagnosticError(parsedDocument, "JPWABC_E3410", "Voice section missing for chunk indexing");
        return false;
    }
    const SectionBlock &voiceSection = sectionIter->second;
    int globalChunkIndex = 0;
    for (auto &line : parsedDocument.m_voiceLines) {
        const int rawIndex = line.m_lineNo - voiceSection.m_startLine - 1;
        if (rawIndex < 0 || rawIndex >= static_cast<int>(voiceSection.m_rawLines.size())) {
            continue;
        }
        const std::string rawLine = PreprocessVoiceRawLine(voiceSection.m_rawLines.at(static_cast<size_t>(rawIndex)));
        line.m_chunks.clear();

        int braceDepth = 0;
        int bracketDepth = 0;
        int directiveParenDepth = 0;
        size_t chunkStart = std::string::npos;
        auto isTopLevel = [&]() { return braceDepth == 0 && bracketDepth == 0 && directiveParenDepth == 0; };
        auto flushChunk = [&](size_t start, size_t endExclusive) {
            if (start == std::string::npos || endExclusive <= start) {
                return;
            }
            ParsedDocument::ParsedVoiceChunk chunk;
            chunk.m_chunkIndex = ++globalChunkIndex;
            chunk.m_lineNo = line.m_lineNo;
            chunk.m_startColumn = static_cast<int>(start) + 1;
            chunk.m_endColumn = static_cast<int>(endExclusive);
            chunk.m_text = rawLine.substr(start, endExclusive - start);
            line.m_chunks.push_back(chunk);
            parsedDocument.m_voiceChunks.push_back(chunk);
        };

        for (size_t i = 0; i < rawLine.size(); ++i) {
            const unsigned char ch = static_cast<unsigned char>(rawLine.at(i));
            if (chunkStart == std::string::npos && std::isspace(ch) != 0) {
                continue;
            }
            if (chunkStart == std::string::npos) {
                chunkStart = i;
            }
            if (std::isspace(ch) != 0 && isTopLevel()) {
                flushChunk(chunkStart, i);
                chunkStart = std::string::npos;
                continue;
            }
            if (rawLine.at(i) == '{') {
                ++braceDepth;
            }
            else if (rawLine.at(i) == '}' && braceDepth > 0) {
                --braceDepth;
            }
            else if (rawLine.at(i) == '[') {
                ++bracketDepth;
            }
            else if (rawLine.at(i) == ']' && bracketDepth > 0) {
                --bracketDepth;
            }
            else if (rawLine.at(i) == '(') {
                if (i > 0 && rawLine.at(i - 1) == '$') {
                    ++directiveParenDepth;
                }
                else if (directiveParenDepth > 0) {
                    ++directiveParenDepth;
                }
            }
            else if (rawLine.at(i) == ')' && directiveParenDepth > 0) {
                --directiveParenDepth;
            }
        }
        if (chunkStart != std::string::npos) {
            flushChunk(chunkStart, rawLine.size());
        }

        for (auto &token : line.m_tokens) {
            token.m_chunkIndex = -1;
            const int tokenStart = token.m_column;
            const int tokenEnd = tokenStart + static_cast<int>(token.m_text.size()) - 1;
            for (auto &chunk : line.m_chunks) {
                if (tokenStart >= chunk.m_startColumn && tokenEnd <= chunk.m_endColumn) {
                    token.m_chunkIndex = chunk.m_chunkIndex;
                    chunk.m_tokenIndexes.push_back(token.m_tokenIndex);
                    break;
                }
            }
        }

        for (const auto &chunk : line.m_chunks) {
            auto it = std::find_if(parsedDocument.m_voiceChunks.begin(), parsedDocument.m_voiceChunks.end(),
                [&](const ParsedDocument::ParsedVoiceChunk &candidate) {
                    return candidate.m_chunkIndex == chunk.m_chunkIndex;
                });
            if (it != parsedDocument.m_voiceChunks.end()) {
                it->m_tokenIndexes = chunk.m_tokenIndexes;
            }
        }
    }

    bool verboseChunkLog = false;
    if (const char *env = std::getenv("JPWABC_VOICE_CHUNK_LOG")) {
        std::string normalized(env);
        std::transform(normalized.begin(), normalized.end(), normalized.begin(),
            [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        verboseChunkLog = normalized == "1" || normalized == "true" || normalized == "yes" || normalized == "on";
    }

    if (verboseChunkLog) {
        for (const auto &line : parsedDocument.m_voiceLines) {
            std::ostringstream msg;
            msg << "Voice chunk slices line=" << line.m_lineNo << " chunks=" << line.m_chunks.size() << " [";
            for (size_t i = 0; i < line.m_chunks.size(); ++i) {
                const auto &chunk = line.m_chunks.at(i);
                if (i > 0) {
                    msg << " | ";
                }
                msg << "#" << chunk.m_chunkIndex << ":" << chunk.m_startColumn << "-" << chunk.m_endColumn << ":"
                    << chunk.m_text;
            }
            msg << "]";
            LogDiagnosticInfo(parsedDocument, "JPWABC_I3411", msg.str(), line.m_lineNo, 1);
        }
    }

    std::ostringstream summary;
    summary << "Voice chunk indexed lines=" << parsedDocument.m_voiceLines.size()
            << ", chunks=" << parsedDocument.m_voiceChunks.size();
    LogDiagnosticInfo(parsedDocument, "JPWABC_I3410", summary.str());
    return true;
}

bool JPWABCInput::ParseVoiceEvents(ParsedDocument &parsedDocument)
{
    // Voice 语法归约：把 token 映射为事件流，并推进小节号、时轴、反复深度。
    parsedDocument.m_voiceEvents.clear();
    parsedDocument.m_overlaySegments.clear();
    parsedDocument.m_r8BeatCuts = 0;
    parsedDocument.m_r8BeatCutPredict = 0;
    parsedDocument.m_r8Dotted = 0;
    parsedDocument.m_r8BeatCutSuppressedTuplet = 0;
    parsedDocument.m_r8BeatCutSuppressedTie = 0;

    if (parsedDocument.m_voiceLines.empty()) {
        LogError("JPWABC import: Voice lexical lines are empty");
        return false;
    }

    int measureIndex = 1;
    int order = 0;
    int repeatDepth = 0;
    double timeline = 0.0;
    std::vector<int> tupletNoteRemainingStack;
    std::map<std::string, int> overlayTypeCounts;
    std::map<std::string, int> overlayTypeIndexes;
    int voiceSymbolIndex = 0;
    int gracePrefixCount = 0;
    int graceSuffixCount = 0;
    double beatInCurrentMeasure = 0.0;
    bool tieScopeActive = false;
    int beatCutCount = 0;
    int beatCutByPredictionCount = 0;
    int dottedSymbolCount = 0;
    int beatCutSuppressedByTupletCount = 0;
    int beatCutSuppressedByTieCount = 0;
    bool endingLabelPending = false;
    // 基于 BarlineScanner 的跨检：确保不会漏掉 barline（即使词法阶段未产出 token）
    std::unordered_map<int, std::vector<ParsedDocument::BarlineBoundary>> boundariesByLine;
    for (const auto &b : parsedDocument.m_barlineBoundaries) {
        boundariesByLine[b.m_lineNo].push_back(b);
    }
    for (auto &kv : boundariesByLine) {
        std::sort(kv.second.begin(), kv.second.end(),
            [](const ParsedDocument::BarlineBoundary &a, const ParsedDocument::BarlineBoundary &b) {
                return a.m_column < b.m_column;
            });
    }
    std::string currentMeasureText;
    auto appendMeasureText = [&](const std::string &text) {
        const std::string t = TrimCopy(text);
        if (t.empty()) return;
        if (!currentMeasureText.empty()) currentMeasureText.push_back(' ');
        currentMeasureText.append(t);
    };
    auto flushMeasureText = [&](int measureNo) {
        const std::string t = TrimCopy(currentMeasureText);
        if (!t.empty()) {
            std::ostringstream msg;
            msg << "Measure " << measureNo << " text(no C:): " << t;
            LogDiagnosticInfo(parsedDocument, "JPWABC_I3602", msg.str());
        }
        currentMeasureText.clear();
    };
    auto findNextRelevantToken = [&](size_t lineIndex, size_t tokenIndex)
        -> const ParsedDocument::ParsedVoiceToken * {
        for (size_t i = lineIndex; i < parsedDocument.m_voiceLines.size(); ++i) {
            const auto &tokens = parsedDocument.m_voiceLines.at(i).m_tokens;
            size_t start = (i == lineIndex) ? (tokenIndex + 1) : 0;
            for (size_t j = start; j < tokens.size(); ++j) {
                const auto &candidate = tokens.at(j);
                if (candidate.m_kind == "control_block" || candidate.m_kind == "directive"
                    || candidate.m_kind == "group_block" || candidate.m_kind == "marker"
                    || candidate.m_kind == "grace_prefix" || candidate.m_kind == "grace_suffix"
                    || candidate.m_kind == "overlay_segment" || candidate.m_kind == "tuplet_start") {
                    continue;
                }
                return &candidate;
            }
        }
        return nullptr;
    };

    static constexpr int kBoundaryColTolerance = 2;
    for (size_t lineIndex = 0; lineIndex < parsedDocument.m_voiceLines.size(); ++lineIndex) {
        const auto &line = parsedDocument.m_voiceLines.at(lineIndex);
        size_t boundaryCursor = 0;
        int lastInsertedBoundaryColumn = -1;
        auto &lineBoundaries = boundariesByLine[line.m_lineNo];
        for (size_t tokenIndex = 0; tokenIndex < line.m_tokens.size(); ++tokenIndex) {
            const auto &token = line.m_tokens.at(tokenIndex);
            // 在处理当前 token 之前，先插入位于其列之前尚未消费的 barline 边界
            while (boundaryCursor < lineBoundaries.size()
                && lineBoundaries[boundaryCursor].m_column <= (token.m_column + kBoundaryColTolerance)) {
                ParsedDocument::ParsedVoiceEvent bEvent;
                const auto &b = lineBoundaries[boundaryCursor];
                bEvent.m_kind = VoiceEventKindFromString(b.m_kind.empty() ? "barline" : b.m_kind);
                bEvent.m_text = b.m_text;
                bEvent.m_lineNo = b.m_lineNo;
                bEvent.m_column = b.m_column;
                bEvent.m_measure = measureIndex;
                bEvent.m_order = ++order;
                bEvent.m_timeStart = timeline;
                bEvent.m_timeDuration = 0.0;
                bEvent.m_timeEnd = timeline;
                parsedDocument.m_voiceEvents.push_back(bEvent);
                // 按边界语义推进小节：|/:|/:|:/||/|] 结束当前小节并开启下一小节
                // 对 |: 特例：若当前小节仍为空（常见于上一行以 | 结束、下一行以 |: 开头），不再额外推进，避免空小节
                bool shouldAdvanceMeasure = (bEvent.m_kind == VEK::Barline || bEvent.m_kind == VEK::RepeatEnd
                    || bEvent.m_kind == VEK::RepeatBoth || bEvent.m_kind == VEK::RepeatStart);
                if (bEvent.m_kind == VEK::RepeatStart && beatInCurrentMeasure <= 1.0e-9) {
                    shouldAdvanceMeasure = false;
                }
                if (shouldAdvanceMeasure) {
                    flushMeasureText(measureIndex);
                    ++measureIndex;
                    beatInCurrentMeasure = 0.0;
                }
                lastInsertedBoundaryColumn = bEvent.m_column;
                ++boundaryCursor;
            }
            ParsedDocument::ParsedVoiceEvent event;
            event.m_text = token.m_text;
            event.m_lineNo = token.m_lineNo;
            event.m_column = token.m_column;
            event.m_measure = measureIndex;
            event.m_order = ++order;
            event.m_timeStart = timeline;
            event.m_timeDuration = 0.0;
            event.m_timeEnd = timeline;

            auto closeTupletIfNeeded = [&]() {
                if (!tupletNoteRemainingStack.empty()) {
                    if (tupletNoteRemainingStack.back() <= 0) {
                        tupletNoteRemainingStack.pop_back();
                    }
                }
            };

            auto forceCloseTupletIfMarked = [&](const std::string &text) {
                if (!tupletNoteRemainingStack.empty() && (text.find(')') != std::string::npos)) {
                    tupletNoteRemainingStack.pop_back();
                }
            };

            // barline/repeat_* 会影响 measureIndex 以及 repeatDepth。
            // 若当前 token 的列与已注入的边界列相同，则跳过 token 的小节推进，避免重复推进
            const bool boundaryAlreadyInjectedHere
                = (lastInsertedBoundaryColumn > 0)
                    && (std::abs(token.m_column - lastInsertedBoundaryColumn) <= kBoundaryColTolerance)
                    && (token.m_kind == "barline" || token.m_kind == "repeat_end" || token.m_kind == "repeat_both"
                        || token.m_kind == "repeat_start");
            if (token.m_kind == "barline") {
                if (boundaryAlreadyInjectedHere) {
                    // 已由扫描边界注入，跳过 token 的重复事件
                    continue;
                }
                event.m_kind = VEK::Barline;
                if (!tupletNoteRemainingStack.empty()) {
                    LogDiagnosticWarning(parsedDocument, "JPWABC_W3402",
                        "Barline encountered in tuplet scope, forcing measure advance", token.m_lineNo, token.m_column);
                    tupletNoteRemainingStack.clear();
                }
                flushMeasureText(measureIndex);
                ++measureIndex;
                beatInCurrentMeasure = 0.0;
            }
            else if (token.m_kind == "repeat_start") {
                if (boundaryAlreadyInjectedHere) {
                    continue;
                }
                event.m_kind = VEK::RepeatStart;
                ++repeatDepth;
            }
            else if (token.m_kind == "repeat_end") {
                if (boundaryAlreadyInjectedHere) {
                    continue;
                }
                event.m_kind = VEK::RepeatEnd;
                if (repeatDepth <= 0) {
                    LogWarning("JPWABC import: repeat end without repeat start at line %d, col %d", token.m_lineNo,
                        token.m_column);
                }
                else {
                    --repeatDepth;
                }
                flushMeasureText(measureIndex);
                ++measureIndex;
                beatInCurrentMeasure = 0.0;
            }
            else if (token.m_kind == "repeat_both") {
                if (boundaryAlreadyInjectedHere) {
                    continue;
                }
                event.m_kind = VEK::RepeatBoth;
                if (repeatDepth <= 0) {
                    LogWarning("JPWABC import: repeat both without repeat start at line %d, col %d", token.m_lineNo,
                        token.m_column);
                }
                else {
                    --repeatDepth;
                }
                ++repeatDepth;
                flushMeasureText(measureIndex);
                ++measureIndex;
                beatInCurrentMeasure = 0.0;
            }
            else if (token.m_kind == "tuplet_start") {
                event.m_kind = VEK::TupletStart;
                int groupSize = 0;
                if (ParseVoiceTupletStart(token.m_text, groupSize)) {
                    tupletNoteRemainingStack.push_back(groupSize);
                }
                appendMeasureText(token.m_text);
            }
            else if (token.m_kind == "grace_prefix") {
                event.m_kind = VEK::GracePrefix;
                ++gracePrefixCount;
                appendMeasureText(token.m_text);
            }
            else if (token.m_kind == "grace_suffix") {
                event.m_kind = VEK::GraceSuffix;
                ++graceSuffixCount;
                appendMeasureText(token.m_text);
            }
            else if (token.m_kind == "overlay_segment") {
                event.m_kind = VEK::OverlaySegment;
                std::string overlayType;
                if (ParseVoiceOverlayType(token.m_text, overlayType)) {
                    const int index = ++overlayTypeIndexes[overlayType];
                    ++overlayTypeCounts[overlayType];
                    event.m_text = overlayType + "#" + std::to_string(index) + ":" + token.m_text;
                    ParsedDocument::ParsedOverlaySegment overlay;
                    overlay.m_type = overlayType;
                    overlay.m_typeIndex = index;
                    overlay.m_rawText = token.m_text;
                    overlay.m_lineNo = token.m_lineNo;
                    overlay.m_column = token.m_column;
                    overlay.m_measure = measureIndex;
                    overlay.m_order = event.m_order;
                    overlay.m_anchorSymbolIndex = voiceSymbolIndex;
                    parsedDocument.m_overlaySegments.push_back(overlay);
                }
                appendMeasureText(token.m_text);
            }
            // timing_control 会写入时轴，用于后续时值推断。
            else if (token.m_kind == "control_block") {
                std::string braceGracePayload;
                if (ParseVoiceBraceGraceMarker(token.m_text, braceGracePayload)) {
                    event.m_kind = VEK::GracePrefix;
                    event.m_text = "[" + braceGracePayload + "]";
                    ++gracePrefixCount;
                    appendMeasureText(event.m_text);
                }
                else if (token.m_text.rfind("{C:", 0) == 0) {
                    event.m_kind = VEK::TimingControl;
                    double duration = 0.0;
                    if (ParseVoiceIgnoredTimingControl(token.m_text)) {
                        // 兼容旧数据中的 {C:x(...)}，按“时值控制占位”直接忽略。
                    }
                    else if (!ParseVoiceTimingControl(token.m_text, duration)) {
                        LogDiagnosticError(parsedDocument, "JPWABC_E3401",
                            "Invalid Voice timing control token: " + token.m_text, token.m_lineNo, token.m_column);
                        return false;
                    }
                    else if (duration < 0.0) {
                        std::ostringstream message;
                        message << "Negative Voice timing duration: " << duration;
                        LogDiagnosticError(
                            parsedDocument, "JPWABC_E3402", message.str(), token.m_lineNo, token.m_column);
                        return false;
                    }
                    else if (!tupletNoteRemainingStack.empty()) {
                        LogDiagnosticWarning(parsedDocument, "JPWABC_W3403",
                            "Timing control ignored in tuplet scope", token.m_lineNo, token.m_column);
                    }
                    else {
                        event.m_timeDuration = duration;
                        event.m_timeEnd = timeline + duration;
                        timeline = event.m_timeEnd;
                    }
                    // 不加入小节文本
                }
                else {
                    event.m_kind = VEK::Control;
                    appendMeasureText(token.m_text);
                }
            }
            else if (token.m_kind == "directive") {
                if (ParseVoiceLineBreakDirective(token.m_text)) {
                    event.m_kind = VEK::LineBreakDirective;
                }
                else {
                    event.m_kind = VEK::Directive;
                }
                appendMeasureText(token.m_text);
            }
            else if (token.m_kind == "group_block") {
                event.m_kind = VEK::Group;
                appendMeasureText(token.m_text);
            }
            else if (token.m_kind == "marker") {
                if (token.m_text == "[") {
                    event.m_kind = VEK::EndingStart;
                    endingLabelPending = true;
                    appendMeasureText(token.m_text);
                }
                else if (token.m_text == "]") {
                    event.m_kind = VEK::EndingEnd;
                    endingLabelPending = false;
                    appendMeasureText(token.m_text);
                }
                else {
                    event.m_kind = VEK::Marker;
                    appendMeasureText(token.m_text);
                }
            }
            else {
                std::string symbolText = token.m_text;
                if (token.m_kind == "symbol") {
                    std::smatch endingLabelMatch;
                    static const std::regex endingLabelRegex(
                        "^\\[?([0-9][0-9\\.,]*)\\+A(?:[+-]?\\d+(?:\\.\\d+)?)\\s*(.*)$");
                    static const std::regex pendingEndingLabelRegex("^([0-9][0-9\\.,]*)\\s*(.*)$");
                    if (std::regex_match(symbolText, endingLabelMatch, endingLabelRegex)) {
                        const bool hasLeadingBracket = !symbolText.empty() && symbolText.front() == '[';
                        if (hasLeadingBracket) {
                            ParsedDocument::ParsedVoiceEvent startEvent = event;
                            startEvent.m_kind = VEK::EndingStart;
                            startEvent.m_text = "[";
                            parsedDocument.m_voiceEvents.push_back(startEvent);
                            endingLabelPending = true;
                        }
                        event.m_kind = VEK::EndingLabel;
                        event.m_text = endingLabelMatch.str(1);
                        endingLabelPending = false;
                        parsedDocument.m_voiceEvents.push_back(event);
                        std::string trailingPayload = TrimCopy(endingLabelMatch.str(2));
                        size_t symbolStart = std::string::npos;
                        for (size_t i = 0; i < trailingPayload.size(); ++i) {
                            const char ch = trailingPayload.at(i);
                            const char prev = (i > 0) ? trailingPayload.at(i - 1) : '\0';
                            const char next = (i + 1 < trailingPayload.size()) ? trailingPayload.at(i + 1) : '\0';
                            const bool pitchHeadSafe
                                = !std::isdigit(static_cast<unsigned char>(prev)) && prev != '.' && prev != '-';
                            const bool isScaleDegreeStart = (ch >= '1' && ch <= '7') && pitchHeadSafe;
                            const bool isPitchTokenStart
                                = (ch == '#' || ch == 'b' || ch == 'z' || ch == 'Z' || isScaleDegreeStart);
                            const bool restHeadSafe = !std::isdigit(static_cast<unsigned char>(prev)) && prev != '.';
                            const bool isRestTokenStart = (ch == '0' && next != '.' && restHeadSafe);
                            if (isPitchTokenStart || isRestTokenStart) {
                                symbolStart = i;
                                break;
                            }
                        }
                        if (symbolStart == std::string::npos) {
                            continue;
                        }
                        symbolText = trailingPayload.substr(symbolStart);
                    }
                    else if (endingLabelPending && std::regex_match(symbolText, endingLabelMatch, pendingEndingLabelRegex)) {
                        event.m_kind = VEK::EndingLabel;
                        event.m_text = endingLabelMatch.str(1);
                        endingLabelPending = false;
                        parsedDocument.m_voiceEvents.push_back(event);
                        std::string trailingPayload = TrimCopy(endingLabelMatch.str(2));
                        if (trailingPayload.empty()) {
                            continue;
                        }
                        symbolText = trailingPayload;
                    }
                    if (endingLabelPending) {
                        endingLabelPending = false;
                    }
                    event.m_text = symbolText;
                }
                appendMeasureText(symbolText);
                int meterCountDirective = 0;
                int meterUnitDirective = 0;
                if (IsUnsupportedFreeMeterToken(symbolText)) {
                    LogDiagnosticError(parsedDocument, "JPWABC_E3413",
                        "Unsupported free meter 0/x in Voice is not supported currently", token.m_lineNo,
                        token.m_column);
                    return false;
                }
                if (ParseVoiceMeterDirective(symbolText, meterCountDirective, meterUnitDirective)) {
                    event.m_kind = VEK::MeterDirective;
                    event.m_text = std::to_string(meterCountDirective) + "/" + std::to_string(meterUnitDirective);
                    parsedDocument.m_voiceEvents.push_back(event);
                    continue;
                }
                if (IsVoiceNoteSymbol(symbolText)) {
                    event.m_kind = VEK::NoteSymbol;
                    ++voiceSymbolIndex;
                    const bool inTupletScope = !tupletNoteRemainingStack.empty();
                    // TODO: '(' / ')' 当前仅用于切分抑制，后续应改为真实 Tie/Slur 语义映射并落盘。
                    const bool hasTieStart = false;
                    const bool hasTieEnd = false;
                    const double symbolDuration = ParseVoiceSymbolBeatUnit(symbolText);
                    if (symbolText.find('.') != std::string::npos) {
                        ++dottedSymbolCount;
                    }
                    event.m_timeDuration = symbolDuration;
                    event.m_timeEnd = timeline + symbolDuration;
                    timeline = event.m_timeEnd;
                    beatInCurrentMeasure += symbolDuration;
                    if (hasTieStart) {
                        tieScopeActive = true;
                    }
                    const ParsedDocument::ParsedVoiceToken *nextToken = findNextRelevantToken(lineIndex, tokenIndex);
                    bool nextWouldOverflow = false;
                    bool nextIsBoundary = false;
                    if (nextToken) {
                        if (nextToken->m_kind == "barline" || nextToken->m_kind == "repeat_end"
                            || nextToken->m_kind == "repeat_both") {
                            nextIsBoundary = true;
                        }
                        if (nextToken->m_kind == "symbol"
                            && (IsVoiceNoteSymbol(nextToken->m_text) || IsVoiceRestSymbol(nextToken->m_text))) {
                            nextWouldOverflow = (beatInCurrentMeasure + ParseVoiceSymbolBeatUnit(nextToken->m_text) > 1.0);
                        }
                    }
                    bool shouldCut = (beatInCurrentMeasure >= 1.0) || (symbolDuration >= 1.0) || nextIsBoundary
                        || nextWouldOverflow;
                    if (nextWouldOverflow) {
                        ++beatCutByPredictionCount;
                    }
                    if (inTupletScope && shouldCut) {
                        ++beatCutSuppressedByTupletCount;
                        shouldCut = false;
                    }
                    if (tieScopeActive && shouldCut) {
                        ++beatCutSuppressedByTieCount;
                        shouldCut = false;
                    }
                    if (hasTieEnd) {
                        tieScopeActive = false;
                    }
                    if (shouldCut) {
                        ++beatCutCount;
                        beatInCurrentMeasure = 0.0;
                    }
                    if (!tupletNoteRemainingStack.empty()) {
                        --tupletNoteRemainingStack.back();
                        closeTupletIfNeeded();
                    }
                    forceCloseTupletIfMarked(symbolText);
                }
                else if (IsVoiceRestSymbol(symbolText)) {
                    event.m_kind = VEK::RestSymbol;
                    ++voiceSymbolIndex;
                    const bool inTupletScope = !tupletNoteRemainingStack.empty();
                    // TODO: '(' / ')' 当前仅用于切分抑制，后续应改为真实 Tie/Slur 语义映射并落盘。
                    const bool hasTieStart = false;
                    const bool hasTieEnd = false;
                    const double symbolDuration = ParseVoiceSymbolBeatUnit(symbolText);
                    if (symbolText.find('.') != std::string::npos) {
                        ++dottedSymbolCount;
                    }
                    event.m_timeDuration = symbolDuration;
                    event.m_timeEnd = timeline + symbolDuration;
                    timeline = event.m_timeEnd;
                    beatInCurrentMeasure += symbolDuration;
                    if (hasTieStart) {
                        tieScopeActive = true;
                    }
                    const ParsedDocument::ParsedVoiceToken *nextToken = findNextRelevantToken(lineIndex, tokenIndex);
                    bool nextWouldOverflow = false;
                    bool nextIsBoundary = false;
                    if (nextToken) {
                        if (nextToken->m_kind == "barline" || nextToken->m_kind == "repeat_end"
                            || nextToken->m_kind == "repeat_both") {
                            nextIsBoundary = true;
                        }
                        if (nextToken->m_kind == "symbol"
                            && (IsVoiceNoteSymbol(nextToken->m_text) || IsVoiceRestSymbol(nextToken->m_text))) {
                            nextWouldOverflow = (beatInCurrentMeasure + ParseVoiceSymbolBeatUnit(nextToken->m_text) > 1.0);
                        }
                    }
                    bool shouldCut = (beatInCurrentMeasure >= 1.0) || (symbolDuration >= 1.0) || nextIsBoundary
                        || nextWouldOverflow;
                    if (nextWouldOverflow) {
                        ++beatCutByPredictionCount;
                    }
                    if (inTupletScope && shouldCut) {
                        ++beatCutSuppressedByTupletCount;
                        shouldCut = false;
                    }
                    if (tieScopeActive && shouldCut) {
                        ++beatCutSuppressedByTieCount;
                        shouldCut = false;
                    }
                    if (hasTieEnd) {
                        tieScopeActive = false;
                    }
                    if (shouldCut) {
                        ++beatCutCount;
                        beatInCurrentMeasure = 0.0;
                    }
                    if (!tupletNoteRemainingStack.empty()) {
                        --tupletNoteRemainingStack.back();
                        closeTupletIfNeeded();
                    }
                    forceCloseTupletIfMarked(symbolText);
                }
                else {
                    event.m_kind = VEK::OtherSymbol;
                    forceCloseTupletIfMarked(token.m_text);
                }
            }

            parsedDocument.m_voiceEvents.push_back(event);
        }
        // 行尾若仍有剩余 barline 边界，全部落入并推进 measure
        while (boundaryCursor < lineBoundaries.size()) {
            ParsedDocument::ParsedVoiceEvent bEvent;
            const auto &b = lineBoundaries[boundaryCursor];
            bEvent.m_kind = VoiceEventKindFromString(b.m_kind.empty() ? "barline" : b.m_kind);
            bEvent.m_text = b.m_text;
            bEvent.m_lineNo = b.m_lineNo;
            bEvent.m_column = b.m_column;
            bEvent.m_measure = measureIndex;
            bEvent.m_order = ++order;
            bEvent.m_timeStart = timeline;
            bEvent.m_timeDuration = 0.0;
            bEvent.m_timeEnd = timeline;
            parsedDocument.m_voiceEvents.push_back(bEvent);
            bool shouldAdvanceMeasure = (bEvent.m_kind == VEK::Barline || bEvent.m_kind == VEK::RepeatEnd
                || bEvent.m_kind == VEK::RepeatBoth || bEvent.m_kind == VEK::RepeatStart);
            if (bEvent.m_kind == VEK::RepeatStart && beatInCurrentMeasure <= 1.0e-9) {
                shouldAdvanceMeasure = false;
            }
            if (shouldAdvanceMeasure) {
                flushMeasureText(measureIndex);
                ++measureIndex;
                beatInCurrentMeasure = 0.0;
            }
            ++boundaryCursor;
        }
    }

    flushMeasureText(measureIndex);

    if (parsedDocument.m_voiceEvents.empty()) {
        LogDiagnosticError(parsedDocument, "JPWABC_E3403", "Voice event list is empty");
        return false;
    }

    if (repeatDepth != 0) {
        std::ostringstream message;
        message << "Repeat markers are imbalanced, depth=" << repeatDepth;
        LogDiagnosticWarning(parsedDocument, "JPWABC_W3401", message.str());
    }

    if (!tupletNoteRemainingStack.empty()) {
        std::ostringstream message;
        message << "Tuplet scope is imbalanced, open count=" << tupletNoteRemainingStack.size();
        LogDiagnosticWarning(parsedDocument, "JPWABC_W3404", message.str());
    }

    {
        std::unordered_map<int, std::vector<ParsedDocument::BarlineBoundary>> lineBoundaries;
        for (const auto &b : parsedDocument.m_barlineBoundaries) {
            lineBoundaries[b.m_lineNo].push_back(b);
        }
        for (auto &kv : lineBoundaries) {
            std::sort(kv.second.begin(), kv.second.end(),
                [](const ParsedDocument::BarlineBoundary &a, const ParsedDocument::BarlineBoundary &b) {
                    return a.m_column < b.m_column;
                });
        }
        std::unordered_map<int, std::vector<size_t>> lineEventIdxs;
        for (size_t idx = 0; idx < parsedDocument.m_voiceEvents.size(); ++idx) {
            lineEventIdxs[parsedDocument.m_voiceEvents[idx].m_lineNo].push_back(idx);
        }
        for (auto &kv : lineEventIdxs) {
            std::sort(kv.second.begin(), kv.second.end(), [&](size_t i, size_t j) {
                const auto &ei = parsedDocument.m_voiceEvents[i];
                const auto &ej = parsedDocument.m_voiceEvents[j];
                if (ei.m_column != ej.m_column) return ei.m_column < ej.m_column;
                return ei.m_order < ej.m_order;
            });
        }

        auto isStaffAnchorDirectiveToken = [](const std::string &text) {
            static const std::regex staffAnchorDirectiveRegex("^\\$\\(\\s*(?:[Tt]rue|[Ff]alse)\\s*,\\s*[^)]*\\)$");
            return std::regex_match(text, staffAnchorDirectiveRegex);
        };

        std::unordered_map<int, bool> directiveOnlyLine;
        bool hasDirectiveAnchorLine = false;
        for (const auto &line : parsedDocument.m_voiceLines) {
            bool onlyDirective = !line.m_tokens.empty();
            for (const auto &token : line.m_tokens) {
                if (token.m_kind != "directive" || !isStaffAnchorDirectiveToken(token.m_text)) {
                    onlyDirective = false;
                    break;
                }
            }
            directiveOnlyLine[line.m_lineNo] = onlyDirective;
            hasDirectiveAnchorLine = hasDirectiveAnchorLine || onlyDirective;
        }

        std::unordered_map<int, std::vector<int>> advanceColumnsByLine;
        std::unordered_map<int, int> advanceCountByLine;
        for (const auto &line : parsedDocument.m_voiceLines) {
            const int lineNo = line.m_lineNo;
            const auto &boundaries = lineBoundaries[lineNo];
            const auto &eventIdxs = lineEventIdxs[lineNo];
            auto hasRenderableBetween = [&](int leftExclusiveCol, int rightCol) {
                for (size_t idx : eventIdxs) {
                    const auto &ev = parsedDocument.m_voiceEvents[idx];
                    if (ev.m_column <= (leftExclusiveCol + kBoundaryColTolerance)) {
                        continue;
                    }
                    if (ev.m_column >= (rightCol - kBoundaryColTolerance)) {
                        continue;
                    }
                    if (ev.m_kind == VEK::NoteSymbol || ev.m_kind == VEK::RestSymbol) {
                        return true;
                    }
                }
                return false;
            };
            std::vector<int> advanceColumns;
            advanceColumns.reserve(boundaries.size());
            int lastAdvanceCol = std::numeric_limits<int>::min() / 2;
            for (const auto &b : boundaries) {
                bool advance = (b.m_kind == "barline" || b.m_kind == "repeat_end" || b.m_kind == "repeat_both"
                    || b.m_kind == "repeat_start");
                if (b.m_kind == "repeat_start") {
                    advance = hasRenderableBetween(lastAdvanceCol, b.m_column);
                }
                if (advance) {
                    advanceColumns.push_back(b.m_column);
                    lastAdvanceCol = b.m_column;
                }
            }
            for (size_t k = 0; k < eventIdxs.size(); ++k) {
                const auto &ev = parsedDocument.m_voiceEvents[eventIdxs[k]];
                bool advanceByToken = (ev.m_kind == VEK::Barline || ev.m_kind == VEK::RepeatEnd
                    || ev.m_kind == VEK::RepeatBoth || ev.m_kind == VEK::RepeatStart);
                if (ev.m_kind == VEK::RepeatStart) {
                    int prevAdvanceCol = std::numeric_limits<int>::min() / 2;
                    for (int col : advanceColumns) {
                        if (col < (ev.m_column - kBoundaryColTolerance)) {
                            prevAdvanceCol = col;
                            continue;
                        }
                        break;
                    }
                    advanceByToken = hasRenderableBetween(prevAdvanceCol, ev.m_column);
                }
                if (!advanceByToken) continue;
                bool covered = false;
                for (int col : advanceColumns) {
                    if (std::abs(col - ev.m_column) <= kBoundaryColTolerance) {
                        covered = true;
                        break;
                    }
                }
                if (!covered) {
                    advanceColumns.push_back(ev.m_column);
                }
            }
            std::sort(advanceColumns.begin(), advanceColumns.end());
            std::vector<int> dedupAdvanceColumns;
            dedupAdvanceColumns.reserve(advanceColumns.size());
            for (int col : advanceColumns) {
                if (!dedupAdvanceColumns.empty()
                    && std::abs(col - dedupAdvanceColumns.back()) <= kBoundaryColTolerance) {
                    continue;
                }
                dedupAdvanceColumns.push_back(col);
            }
            advanceColumns.swap(dedupAdvanceColumns);
            advanceCountByLine[lineNo] = static_cast<int>(advanceColumns.size());
            advanceColumnsByLine[lineNo] = advanceColumns;
        }

        std::unordered_map<int, int> systemByLine;
        std::unordered_map<int, int> staffByLine;
        std::unordered_map<int, int> measureBaseByLine;
        if (hasDirectiveAnchorLine) {
            int systemIndex = 0;
            int staffOrdinal = 0;
            bool pendingNewSystem = true;
            for (const auto &line : parsedDocument.m_voiceLines) {
                const int lineNo = line.m_lineNo;
                if (directiveOnlyLine[lineNo]) {
                    pendingNewSystem = true;
                    continue;
                }
                if (pendingNewSystem) {
                    ++systemIndex;
                    staffOrdinal = 0;
                    pendingNewSystem = false;
                }
                ++staffOrdinal;
                systemByLine[lineNo] = systemIndex;
                staffByLine[lineNo] = staffOrdinal;
            }

            std::unordered_map<int, int> maxAdvanceBySystem;
            for (const auto &line : parsedDocument.m_voiceLines) {
                const int lineNo = line.m_lineNo;
                if (directiveOnlyLine[lineNo]) {
                    continue;
                }
                const int systemIndex = systemByLine[lineNo];
                const int lineAdvanceCount = advanceCountByLine[lineNo];
                maxAdvanceBySystem[systemIndex] = std::max(maxAdvanceBySystem[systemIndex], lineAdvanceCount);
            }
            std::unordered_map<int, int> measureBaseBySystem;
            int currentMeasureBase = 1;
            for (int systemIndex = 1; systemIndex <= static_cast<int>(maxAdvanceBySystem.size()); ++systemIndex) {
                measureBaseBySystem[systemIndex] = currentMeasureBase;
                currentMeasureBase += maxAdvanceBySystem[systemIndex];
            }
            for (const auto &line : parsedDocument.m_voiceLines) {
                const int lineNo = line.m_lineNo;
                if (directiveOnlyLine[lineNo]) {
                    continue;
                }
                measureBaseByLine[lineNo] = measureBaseBySystem[systemByLine[lineNo]];
            }
        }
        else {
            int currentMeasureBase = 1;
            for (const auto &line : parsedDocument.m_voiceLines) {
                const int lineNo = line.m_lineNo;
                if (directiveOnlyLine[lineNo]) {
                    continue;
                }
                systemByLine[lineNo] = lineNo;
                staffByLine[lineNo] = 1;
                measureBaseByLine[lineNo] = currentMeasureBase;
                currentMeasureBase += advanceCountByLine[lineNo];
            }
        }

        for (const auto &line : parsedDocument.m_voiceLines) {
            const int lineNo = line.m_lineNo;
            const auto &eventIdxs = lineEventIdxs[lineNo];
            const auto &advanceColumns = advanceColumnsByLine[lineNo];
            const int measureBase = measureBaseByLine.contains(lineNo) ? measureBaseByLine[lineNo] : 1;
            const int staffNo = staffByLine.contains(lineNo) ? staffByLine[lineNo] : 0;
            for (size_t k = 0; k < eventIdxs.size(); ++k) {
                const size_t evIdx = eventIdxs[k];
                auto &ev = parsedDocument.m_voiceEvents[evIdx];
                int cnt = 0;
                for (int col : advanceColumns) {
                    if (col <= (ev.m_column + kBoundaryColTolerance)) ++cnt;
                }
                const bool evIsAdvanceBoundary = (ev.m_kind == VEK::Barline || ev.m_kind == VEK::RepeatStart
                    || ev.m_kind == VEK::RepeatEnd || ev.m_kind == VEK::RepeatBoth);
                if (evIsAdvanceBoundary) {
                    if (cnt > 0) --cnt;
                }
                ev.m_measure = measureBase + cnt;
                ev.m_staff = staffNo;
            }
        }
    }

    std::ostringstream voiceSummary;
    voiceSummary << "Voice events parsed=" << parsedDocument.m_voiceEvents.size() << ", measures=" << measureIndex
                 << ", timeline=" << std::fixed << std::setprecision(6) << timeline;
    if (!overlayTypeCounts.empty()) {
        voiceSummary << ", overlays=";
        bool first = true;
        for (const auto &[type, count] : overlayTypeCounts) {
            if (!first) {
                voiceSummary << ",";
            }
            voiceSummary << type << ":" << count;
            first = false;
        }
    }
    if (!parsedDocument.m_overlaySegments.empty()) {
        voiceSummary << ", overlayAnchors=" << parsedDocument.m_overlaySegments.size();
    }
    if ((gracePrefixCount > 0) || (graceSuffixCount > 0)) {
        voiceSummary << ", gracePrefix=" << gracePrefixCount << ", graceSuffix=" << graceSuffixCount;
    }
    voiceSummary << ", beatCuts=" << beatCutCount << ", beatCutPredict=" << beatCutByPredictionCount
                 << ", dotted=" << dottedSymbolCount << ", beatCutSuppressedTuplet="
                 << beatCutSuppressedByTupletCount << ", beatCutSuppressedTie=" << beatCutSuppressedByTieCount;
    parsedDocument.m_r8BeatCuts = beatCutCount;
    parsedDocument.m_r8BeatCutPredict = beatCutByPredictionCount;
    parsedDocument.m_r8Dotted = dottedSymbolCount;
    parsedDocument.m_r8BeatCutSuppressedTuplet = beatCutSuppressedByTupletCount;
    parsedDocument.m_r8BeatCutSuppressedTie = beatCutSuppressedByTieCount;
    LogDiagnosticInfo(parsedDocument, "JPWABC_I3401", voiceSummary.str());
    return true;
}

// 为 Voice 事件流构建全量 elementIndex，供 Attachment 绑定（@@index 锚点）使用。
//
// 规则（来自 jpwabc_解析流程规则.md §3.2）：
//   - 必须覆盖：音符、休止符、小节线、括号 ( )、换行指令 $(true)、行内拍号指令
//   - 禁止只对"可渲染音符"建索引（否则锚点漂移）
//   - TimingControl 事件跳过不计入索引
//
// IndexedElement.m_attachable=true 表示该元素可作为 Attachment 的锚点。
bool JPWABCInput::BuildVoiceElementIndex(ParsedDocument &parsedDocument)
{
    parsedDocument.m_indexedElements.clear();
    if (parsedDocument.m_voiceEvents.empty()) {
        LogDiagnosticError(parsedDocument, "JPWABC_E3420", "Voice events missing for element index");
        return false;
    }

    bool verboseChunkLog = false;
    if (const char *env = std::getenv("JPWABC_VOICE_CHUNK_LOG")) {
        std::string normalized(env);
        std::transform(normalized.begin(), normalized.end(), normalized.begin(),
            [](const unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
        verboseChunkLog = normalized == "1" || normalized == "true" || normalized == "yes" || normalized == "on";
    }

    int elementIndex = 0;
    int attachableIndexedCount = 0;
    auto resolveMatchedToken = [&](const ParsedDocument::ParsedVoiceEvent &event) -> const ParsedDocument::ParsedVoiceToken * {
        const auto lineIter
            = std::find_if(parsedDocument.m_voiceLines.begin(), parsedDocument.m_voiceLines.end(),
                [&](const ParsedDocument::ParsedVoiceLine &line) { return line.m_lineNo == event.m_lineNo; });
        if (lineIter == parsedDocument.m_voiceLines.end()) {
            return nullptr;
        }
        const auto tokenIter = std::find_if(lineIter->m_tokens.begin(), lineIter->m_tokens.end(),
            [&](const ParsedDocument::ParsedVoiceToken &token) {
                return token.m_column == event.m_column
                    || (event.m_column >= token.m_column
                        && event.m_column < token.m_column + static_cast<int>(token.m_text.size()));
            });
        if (tokenIter == lineIter->m_tokens.end()) {
            return nullptr;
        }
        return &(*tokenIter);
    };
    auto sameChunk = [&](const ParsedDocument::ParsedVoiceEvent &lhs, const ParsedDocument::ParsedVoiceEvent &rhs) {
        const auto *lhsToken = resolveMatchedToken(lhs);
        const auto *rhsToken = resolveMatchedToken(rhs);
        return lhsToken && rhsToken && lhsToken->m_chunkIndex >= 0 && lhsToken->m_chunkIndex == rhsToken->m_chunkIndex;
    };
    auto findPrevNonTiming = [&](size_t index) -> const ParsedDocument::ParsedVoiceEvent * {
        if (index == 0) {
            return nullptr;
        }
        for (size_t j = index; j > 0; --j) {
            const auto &candidate = parsedDocument.m_voiceEvents.at(j - 1);
            if (candidate.m_kind == VEK::TimingControl) {
                continue;
            }
            return &candidate;
        }
        return nullptr;
    };
    auto findNextNonTiming = [&](size_t index) -> const ParsedDocument::ParsedVoiceEvent * {
        for (size_t j = index + 1; j < parsedDocument.m_voiceEvents.size(); ++j) {
            const auto &candidate = parsedDocument.m_voiceEvents.at(j);
            if (candidate.m_kind == VEK::TimingControl) {
                continue;
            }
            return &candidate;
        }
        return nullptr;
    };
    auto findPrevAttachableSameChunk = [&](size_t index, const ParsedDocument::ParsedVoiceEvent &target)
        -> const ParsedDocument::ParsedVoiceEvent * {
        if (index == 0) {
            return nullptr;
        }
        for (size_t j = index; j > 0; --j) {
            const auto &candidate = parsedDocument.m_voiceEvents.at(j - 1);
            const bool attachable = (candidate.m_kind == VEK::NoteSymbol || candidate.m_kind == VEK::RestSymbol);
            if (attachable && sameChunk(candidate, target)) {
                return &candidate;
            }
        }
        return nullptr;
    };

    for (size_t i = 0; i < parsedDocument.m_voiceEvents.size(); ++i) {
        const auto &event = parsedDocument.m_voiceEvents.at(i);
        const auto *eventToken = resolveMatchedToken(event);
        if (event.m_kind == VEK::GracePrefix && (i + 1) < parsedDocument.m_voiceEvents.size()) {
            const auto &nextEvent = parsedDocument.m_voiceEvents.at(i + 1);
            const bool nextAttachable = (nextEvent.m_kind == VEK::NoteSymbol || nextEvent.m_kind == VEK::RestSymbol);
            if (nextAttachable && sameChunk(event, nextEvent)) {
                continue;
            }
        }
        if (event.m_kind == VEK::Control && (i + 1) < parsedDocument.m_voiceEvents.size()) {
            const auto &nextEvent = parsedDocument.m_voiceEvents.at(i + 1);
            const bool nextAttachable = (nextEvent.m_kind == VEK::NoteSymbol || nextEvent.m_kind == VEK::RestSymbol);
            if (nextAttachable && sameChunk(event, nextEvent)) {
                continue;
            }
        }
        if (event.m_kind == VEK::OtherSymbol && event.m_text == ")" && i > 0) {
            if (findPrevAttachableSameChunk(i, event) != nullptr) {
                continue;
            }
        }

        const bool isBracketSymbol
            = (event.m_kind == VEK::OtherSymbol && (event.m_text == "(" || event.m_text == ")"));
        const bool isBraceControlElement = (event.m_kind == VEK::Control || event.m_kind == VEK::TupletStart);
        const bool isGraceElement = (event.m_kind == VEK::GracePrefix || event.m_kind == VEK::GraceSuffix);
        const bool isBarlineElement = (event.m_kind == VEK::Barline || event.m_kind == VEK::RepeatStart
            || event.m_kind == VEK::RepeatEnd || event.m_kind == VEK::RepeatBoth);
        const bool isLineBreakDirective = (event.m_kind == VEK::LineBreakDirective);
        const bool isMeterDirective = (event.m_kind == VEK::MeterDirective);
        const bool attachable = (event.m_kind == VEK::NoteSymbol || event.m_kind == VEK::RestSymbol);
        const bool shouldIndex
            = attachable || isBracketSymbol || isBarlineElement || isBraceControlElement || isGraceElement
            || isLineBreakDirective || isMeterDirective;
        if (!shouldIndex) {
            continue;
        }
        int addressableUnits = 1;
        if (attachable) {
            // `@m,n` binds by per-measure addressable element index, not raw event count.
            addressableUnits = CountAttachmentAddressableElementsInSymbol(event.m_text);
            if (event.m_kind == VEK::RestSymbol) {
                addressableUnits = std::max(addressableUnits, CountRestAnchorUnits(event.m_text));
            }
        }
        for (int anchorUnit = 0; anchorUnit < addressableUnits; ++anchorUnit) {
            ParsedDocument::IndexedElement indexed;
            indexed.m_elementIndex = ++elementIndex;
            indexed.m_kind = event.m_kind;
            indexed.m_lineNo = event.m_lineNo;
            indexed.m_column = event.m_column + anchorUnit;
            indexed.m_measure = event.m_measure;
            indexed.m_order = event.m_order;
            indexed.m_atomIndex = (attachable && addressableUnits > 1) ? (anchorUnit + 1) : -1;
            indexed.m_attachable = attachable;
            if (attachable) {
                ++attachableIndexedCount;
            }

            if (eventToken) {
                indexed.m_tokenIndex = eventToken->m_tokenIndex;
                indexed.m_chunkIndex = eventToken->m_chunkIndex;
            }
            parsedDocument.m_indexedElements.push_back(indexed);
            if (verboseChunkLog) {
                std::string textForLog = event.m_text;
                if (event.m_kind == VEK::RestSymbol && addressableUnits > 1) {
                    textForLog = "0_";
                }
                if (attachable && i > 0) {
                    const auto &prevEvent = parsedDocument.m_voiceEvents.at(i - 1);
                    if ((prevEvent.m_kind == VEK::GracePrefix || prevEvent.m_kind == VEK::Control)
                        && prevEvent.m_lineNo == event.m_lineNo) {
                        const auto *prevToken = resolveMatchedToken(prevEvent);
                        if (prevToken && eventToken && sameChunk(prevEvent, event)) {
                            textForLog = prevToken->m_text + event.m_text;
                        }
                    }
                }
                if (attachable) {
                    const auto *prevEvent = findPrevNonTiming(i);
                    if (!textForLog.empty() && textForLog.front() == ')' && prevEvent
                        && (prevEvent->m_kind == VEK::NoteSymbol || prevEvent->m_kind == VEK::RestSymbol)
                        && sameChunk(*prevEvent, event)) {
                        textForLog.erase(textForLog.begin());
                    }
                    for (size_t j = i + 1; j < parsedDocument.m_voiceEvents.size(); ++j) {
                        const auto &candidate = parsedDocument.m_voiceEvents.at(j);
                        if (candidate.m_kind == VEK::TimingControl) {
                            continue;
                        }
                        if (candidate.m_kind == VEK::OtherSymbol && candidate.m_text == ")" && sameChunk(event, candidate)) {
                            textForLog += ")";
                            break;
                        }
                        const bool candidateAttachable
                            = (candidate.m_kind == VEK::NoteSymbol || candidate.m_kind == VEK::RestSymbol);
                        if (candidateAttachable && sameChunk(event, candidate)) {
                            break;
                        }
                    }
                    const auto *nextEvent = findNextNonTiming(i);
                    if (nextEvent && nextEvent->m_kind == VEK::OtherSymbol && nextEvent->m_text == ")"
                        && sameChunk(event, *nextEvent)) {
                        if (textForLog.empty() || textForLog.back() != ')') {
                            textForLog += ")";
                        }
                    }
                    if (nextEvent && (nextEvent->m_kind == VEK::NoteSymbol || nextEvent->m_kind == VEK::RestSymbol)
                        && !nextEvent->m_text.empty() && nextEvent->m_text.front() == ')' && sameChunk(event, *nextEvent)) {
                        if (textForLog.empty() || textForLog.back() != ')') {
                            textForLog += ")";
                        }
                    }
                }
                textForLog = RemoveVoiceTimingControlBlocks(textForLog);
                std::ostringstream msg;
                msg << "Voice element slice#" << indexed.m_order << " index#" << indexed.m_elementIndex
                    << " attachable=" << (indexed.m_attachable ? "true" : "false") << " kind=" << VoiceEventKindToString(indexed.m_kind)
                    << " line=" << indexed.m_lineNo << " col=" << indexed.m_column << " chunk=" << indexed.m_chunkIndex
                    << " token=" << indexed.m_tokenIndex << " measure=" << indexed.m_measure << " text=" << textForLog;
                LogDiagnosticInfo(parsedDocument, "JPWABC_I3422", msg.str(), indexed.m_lineNo, indexed.m_column);
            }
        }
    }

    std::ostringstream summary;
    const size_t attachableCount = static_cast<size_t>(attachableIndexedCount);
    const size_t indexedCount = parsedDocument.m_indexedElements.size();
    summary << "Voice element indexed total=" << indexedCount << ", attachable=" << attachableCount
            << ", structural=" << (indexedCount - attachableCount);
    LogDiagnosticInfo(parsedDocument, "JPWABC_I3421", summary.str());
    return true;
}

/**
 * @brief 基于 Voice elementIndex 对附件锚点做后置绑定归约。
 *
 * 该阶段仅解析锚点到 elementIndex/measure 的稳定映射，不直接分配到 MEI 节点，
 * 供后续语义与映射阶段复用，避免在 Words 语法层做跨节绑定。
 */
bool JPWABCInput::ResolveAttachmentBindingsByElementIndex(ParsedDocument &parsedDocument)
{
    parsedDocument.m_attachmentBindings.clear();
    parsedDocument.m_attachmentBindings.reserve(parsedDocument.m_attachments.size());

    if (parsedDocument.m_attachments.empty()) {
        LogDiagnosticInfo(parsedDocument, "JPWABC_I4112", "Attachment binding resolved: 0 entries");
        return true;
    }

    std::unordered_map<int, int> measureByElementIndex;
    std::vector<int> attachableElementIndices;
    std::unordered_map<int, std::vector<int>> attachableByMeasure;
    for (const auto &indexed : parsedDocument.m_indexedElements) {
        measureByElementIndex[indexed.m_elementIndex] = indexed.m_measure;
        if (!indexed.m_attachable || indexed.m_elementIndex <= 0) {
            continue;
        }
        attachableElementIndices.push_back(indexed.m_elementIndex);
        attachableByMeasure[indexed.m_measure].push_back(indexed.m_elementIndex);
    }
    std::sort(attachableElementIndices.begin(), attachableElementIndices.end());
    for (auto &entry : attachableByMeasure) {
        auto &bucket = entry.second;
        std::sort(bucket.begin(), bucket.end());
    }

    int resolvedCount = 0;
    int fallbackCount = 0;
    for (size_t i = 0; i < parsedDocument.m_attachments.size(); ++i) {
        const auto &attachment = parsedDocument.m_attachments.at(i);
        ParsedDocument::ResolvedAttachmentBinding binding;
        binding.m_attachmentOrdinal = static_cast<int>(i);
        binding.m_lineNo = attachment.m_lineNo;
        if (attachment.m_measure > 0) {
            binding.m_resolvedMeasure = attachment.m_measure;
        }
        else if (attachment.m_barlineMeasure > 0) {
            binding.m_resolvedMeasure = attachment.m_barlineMeasure;
        }
        else {
            binding.m_resolvedMeasure = 1;
        }

        auto resolveByGlobalIndex = [&](int globalIndex) -> bool {
            const auto exactIt = measureByElementIndex.find(globalIndex);
            if (exactIt != measureByElementIndex.end()) {
                binding.m_resolvedElementIndex = globalIndex;
                binding.m_resolvedMeasure = exactIt->second;
                binding.m_source = "global";
                binding.m_resolved = true;
                return true;
            }
            if (attachableElementIndices.empty()) {
                return false;
            }
            const auto lb = std::lower_bound(attachableElementIndices.begin(), attachableElementIndices.end(), globalIndex);
            if (lb != attachableElementIndices.begin()) {
                const int prevElementIndex = *(lb - 1);
                const auto prevIt = measureByElementIndex.find(prevElementIndex);
                if (prevIt != measureByElementIndex.end()) {
                    binding.m_resolvedElementIndex = prevElementIndex;
                    binding.m_resolvedMeasure = prevIt->second;
                    binding.m_source = "global-nearest-prev";
                    binding.m_resolved = true;
                    return true;
                }
            }
            if (lb != attachableElementIndices.end()) {
                const int nextElementIndex = *lb;
                const auto nextIt = measureByElementIndex.find(nextElementIndex);
                if (nextIt != measureByElementIndex.end()) {
                    binding.m_resolvedElementIndex = nextElementIndex;
                    binding.m_resolvedMeasure = nextIt->second;
                    binding.m_source = "global-nearest-next";
                    binding.m_resolved = true;
                    return true;
                }
            }
            return false;
        };

        if (attachment.m_globalIndex > 0) {
            resolveByGlobalIndex(attachment.m_globalIndex);
        }
        if (!binding.m_resolved && attachment.m_measure > 0 && attachment.m_note > 0) {
            const auto measureIt = attachableByMeasure.find(attachment.m_measure);
            if (measureIt != attachableByMeasure.end()) {
                const auto &bucket = measureIt->second;
                const int localIndex = attachment.m_note - 1;
                if (localIndex >= 0 && localIndex < static_cast<int>(bucket.size())) {
                    binding.m_resolvedElementIndex = bucket.at(static_cast<size_t>(localIndex));
                    binding.m_resolvedMeasure = attachment.m_measure;
                    binding.m_source = "measure-note";
                    binding.m_resolved = true;
                }
            }
        }
        if (!binding.m_resolved && attachment.m_barlineMeasure > 0) {
            binding.m_source = "barline-measure";
            ++fallbackCount;
        }
        else if (!binding.m_resolved) {
            binding.m_source = "none";
            ++fallbackCount;
            std::ostringstream warn;
            warn << "Attachment anchor unresolved at line " << attachment.m_lineNo << ": type=" << attachment.m_type
                 << ", token=" << attachment.m_anchorToken;
            LogDiagnosticWarning(parsedDocument, "JPWABC_W4115", warn.str(), attachment.m_lineNo, 0);
        }
        else {
            ++resolvedCount;
        }
        parsedDocument.m_attachmentBindings.push_back(binding);
    }

    std::ostringstream summary;
    summary << "Attachment binding resolved total=" << parsedDocument.m_attachmentBindings.size()
            << ", resolved=" << resolvedCount << ", fallback=" << fallbackCount;
    LogDiagnosticInfo(parsedDocument, "JPWABC_I4112", summary.str());
    return true;
}

// 将原始 Voice 事件流映射为规范化的 ResolvedEvent 列表（M1 里程碑）。
//
// 目标：为每个 NoteSymbol/RestSymbol 事件填写 m_resolvedDuration/m_resolvedDots/m_resolvedQuarter。
// 当前实现为直接字段搬运（保证产物存在），后续里程碑会替换为 DurationResolver。
//
// {C:N} 时值控制块的处理逻辑：
//   - 扫描 TimingControl 事件，找其后最近的 NoteSymbol/RestSymbol
//   - 把 N（四分音符拍数）覆盖到该音符的 m_timeDuration
//   - 若 N <= 0 或找不到目标音符，忽略
bool JPWABCInput::ResolveDurations(ParsedDocument &parsedDocument)
{
    parsedDocument.m_resolvedEvents.clear();
    parsedDocument.m_resolvedEvents.reserve(parsedDocument.m_voiceEvents.size());

    std::unordered_map<int, double> explicitTimingByOrder;
    for (size_t i = 0; i < parsedDocument.m_voiceEvents.size(); ++i) {
        const auto &ev = parsedDocument.m_voiceEvents.at(i);
        if (ev.m_kind != VEK::TimingControl || ev.m_timeDuration <= 0.0) {
            continue;
        }
        int nextIdx = -1;
        for (size_t j = i + 1; j < parsedDocument.m_voiceEvents.size(); ++j) {
            const auto &cand = parsedDocument.m_voiceEvents.at(j);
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
            const auto &owner = parsedDocument.m_voiceEvents.at(static_cast<size_t>(nextIdx));
            explicitTimingByOrder[owner.m_order] = ev.m_timeDuration;
            continue;
        }
        for (size_t j = i; j > 0; --j) {
            const auto &cand = parsedDocument.m_voiceEvents.at(j - 1);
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
    for (const auto &ev : parsedDocument.m_voiceEvents) {
        ParsedDocument::ResolvedEvent out;
        out.m_kind = ev.m_kind;
        out.m_text = ev.m_text;
        out.m_lineNo = ev.m_lineNo;
        out.m_column = ev.m_column;
        out.m_measure = ev.m_measure;
        out.m_staff = ev.m_staff;
        out.m_order = ev.m_order;
        out.m_startBeat = ev.m_timeStart;
        out.m_durationBeat = ev.m_timeDuration;
        out.m_endBeat = ev.m_timeEnd;
        if (ev.m_kind == VEK::RestSymbol) {
            const auto it = explicitTimingByOrder.find(ev.m_order);
            if (it != explicitTimingByOrder.end() && it->second > 0.0) {
                out.m_durationBeat = it->second;
                out.m_endBeat = out.m_startBeat + it->second;
            }
        }
        parsedDocument.m_resolvedEvents.push_back(out);
    }

    std::ostringstream msg;
    msg << "ResolvedEvent generated: " << parsedDocument.m_resolvedEvents.size();
    LogDiagnosticInfo(parsedDocument, "JPWABC_I3501", msg.str());
    return true;
}

/**
 * BarlineScanner：在跳过 {} / $() 及“和弦/倚音 [] 小语法岛”情况下做最长匹配扫描。
 */
bool JPWABCInput::ScanBarlineBoundaries(ParsedDocument &parsedDocument)
{
    parsedDocument.m_barlineBoundaries.clear();
    const auto sectionIter = parsedDocument.m_sections.find("Voice");
    if (sectionIter == parsedDocument.m_sections.end()) {
        LogDiagnosticError(parsedDocument, "JPWABC_E3701", "Voice section missing for barline scan");
        return false;
    }
    const SectionBlock &voice = sectionIter->second;

    auto skipIsland = [&](const std::string &line, size_t &i) -> bool {
        const char ch = line.at(i);
        if (ch == '{') {
            size_t end = i;
            if (ParseBalancedToken(line, i, '{', '}', end)) {
                i = end - 1;
                return true;
            }
        }
        else if (ch == '[') {
            size_t end = i;
            if (ParseBalancedToken(line, i, '[', ']', end)) {
                const std::string candidate = line.substr(i, end - i);
                bool isAfterGrace = false;
                if (ParseVoiceChordBracketToken(candidate) || ParseVoiceGraceMarker(candidate, isAfterGrace)) {
                    i = end - 1;
                    return true;
                }
            }
        }
        else if (ch == '$' && (i + 1 < line.size()) && line.at(i + 1) == '(') {
            size_t end = i + 1;
            if (ParseBalancedToken(line, i + 1, '(', ')', end)) {
                i = end - 1;
                return true;
            }
        }
        return false;
    };

    int boundaryCount = 0;
    for (size_t idx = 0; idx < voice.m_rawLines.size(); ++idx) {
        const std::string rawLine = PreprocessVoiceRawLine(voice.m_rawLines.at(idx));
        const std::vector<bool> parenMask = BuildSameLineParenMask(rawLine);
        const int lineNo = voice.m_startLine + static_cast<int>(idx) + 1;
        for (size_t i = 0; i < rawLine.size(); ++i) {
            const char ch = rawLine.at(i);
            if (ch == '{' || ch == '[' || ch == '$') {
                if (skipIsland(rawLine, i)) {
                    continue;
                }
            }
            if (i < parenMask.size() && parenMask[i]) {
                continue;
            }
            if (ch == '|'
                || (ch == ':' && i + 1 < rawLine.size()
                    && (rawLine.at(i + 1) == '|' || rawLine.at(i + 1) == ':'))) {
                std::string kind;
                std::string text;
                size_t consumed = 0;
                if (TryConsumeVoiceBarlineToken(rawLine, i, kind, text, consumed)) {
                    ParsedDocument::BarlineBoundary b;
                    b.m_kind = kind;
                    b.m_text = text;
                    b.m_lineNo = lineNo;
                    b.m_column = static_cast<int>(i) + 1;
                    parsedDocument.m_barlineBoundaries.push_back(b);
                    ++boundaryCount;
                    i += (consumed - 1);
                    continue;
                }
            }
        }
    }

    std::ostringstream msg;
    msg << "BarlineScanner found " << boundaryCount << " boundaries";
    LogDiagnosticInfo(parsedDocument, "JPWABC_I3701", msg.str());
    return true;
}

// 基于 BarlineBoundary 列表构建小节图（MeasureGraphNode 链）。
//
// 每个 MeasureGraphNode 记录：
//   m_measure          — 小节编号（从 1 起）
//   m_leftBoundaryIndex  — 当前小节左侧小节线在 m_barlineBoundaries 中的索引（-1=首节）
//   m_rightBoundaryIndex — 当前小节右侧小节线索引（-1=末节）
//
// 特殊规则（示例推导）：
//   输入：| 1 2 3 4 |: 5 :|: 6 :| 7 |
//   边界序列：| |: :|: :| |
//   构建过程：
//     1. 初始节点 measure=1
//     2. 遇到 |  → cur.right=0, 新建 measure=2
//     3. 遇到 |: → 前面有可渲染符号 → cur.right=1, 新建 measure=3, left=1
//     4. 遇到 :|:→ cur.left=2, cur.right=2, 新建 measure=4, left=2
//     5. 遇到 :| → cur.right=3, 新建 measure=5
//     6. 遇到 |  → cur.right=4, 新建 measure=6
bool JPWABCInput::BuildMeasureGraph(ParsedDocument &parsedDocument)
{
    parsedDocument.m_measureGraph.clear();
    int currentMeasure = 1;
    ParsedDocument::MeasureGraphNode node;
    node.m_measure = currentMeasure;
    parsedDocument.m_measureGraph.push_back(node);
    auto hasRenderableBeforeBoundary = [&](const ParsedDocument::MeasureGraphNode &cur,
                                           const ParsedDocument::BarlineBoundary &boundary) {
        int leftIdx = cur.m_leftBoundaryIndex;
        int leftLine = std::numeric_limits<int>::min();
        int leftCol = std::numeric_limits<int>::min();
        if (leftIdx >= 0 && static_cast<size_t>(leftIdx) < parsedDocument.m_barlineBoundaries.size()) {
            const auto &leftBoundary = parsedDocument.m_barlineBoundaries.at(static_cast<size_t>(leftIdx));
            leftLine = leftBoundary.m_lineNo;
            leftCol = leftBoundary.m_column;
        }
        for (const auto &ev : parsedDocument.m_voiceEvents) {
            if (ev.m_kind != VEK::NoteSymbol && ev.m_kind != VEK::RestSymbol) {
                continue;
            }
            if (ev.m_lineNo > boundary.m_lineNo
                || (ev.m_lineNo == boundary.m_lineNo && ev.m_column >= boundary.m_column)) {
                continue;
            }
            if (leftIdx >= 0
                && (ev.m_lineNo < leftLine || (ev.m_lineNo == leftLine && ev.m_column <= leftCol))) {
                continue;
            }
            return true;
        }
        return false;
    };

    for (size_t i = 0; i < parsedDocument.m_barlineBoundaries.size(); ++i) {
        const auto &b = parsedDocument.m_barlineBoundaries.at(i);
        const std::string &kind = b.m_kind;

        if (kind == "repeat_start") {
            // |: 归属到后一个小节的 left 属性；若前面无可渲染符号则不重复切分
            auto &cur = parsedDocument.m_measureGraph.back();
            if (hasRenderableBeforeBoundary(cur, b)) {
                cur.m_rightBoundaryIndex = static_cast<int>(i);
                ++currentMeasure;
                ParsedDocument::MeasureGraphNode next;
                next.m_measure = currentMeasure;
                next.m_leftBoundaryIndex = static_cast<int>(i);
                parsedDocument.m_measureGraph.push_back(next);
            }
            else {
                cur.m_leftBoundaryIndex = static_cast<int>(i);
            }
        }
        else if (kind == "repeat_both") {
            auto &cur = parsedDocument.m_measureGraph.back();
            cur.m_leftBoundaryIndex = static_cast<int>(i);
            cur.m_rightBoundaryIndex = static_cast<int>(i);
            ++currentMeasure;
            ParsedDocument::MeasureGraphNode next;
            next.m_measure = currentMeasure;
            next.m_leftBoundaryIndex = static_cast<int>(i);
            parsedDocument.m_measureGraph.push_back(next);
        }
        else if (kind == "repeat_end" || kind == "barline") {
            auto &cur = parsedDocument.m_measureGraph.back();
            cur.m_rightBoundaryIndex = static_cast<int>(i);
            ++currentMeasure;
            ParsedDocument::MeasureGraphNode next;
            next.m_measure = currentMeasure;
            next.m_leftBoundaryIndex = static_cast<int>(i);
            parsedDocument.m_measureGraph.push_back(next);
        }
    }

    std::ostringstream msg;
    msg << "MeasureGraph built: nodes=" << parsedDocument.m_measureGraph.size();
    LogDiagnosticInfo(parsedDocument, "JPWABC_I3801", msg.str());
    return true;
}

// 扫描 Voice 事件流中的 EndingStart/EndingEnd 对，生成 EndingRange 区间列表。
//
// EndingRange 记录：
//   m_startMeasure / m_endMeasure — 小节范围（包含两端）
//   m_numbers                     — 反复段编号字符串（如 "1" 或 "1,2"）
//
// 不完整的括号（只有起点或只有终点）产生 warning 并跳过，不中止流程。
bool JPWABCInput::BuildEndingRanges(ParsedDocument &parsedDocument)
{
    parsedDocument.m_endingRanges.clear();

    bool inEnding = false;
    int startMeasure = 0;
    std::string numbers;
    int openLine = 0;
    int warnCount = 0;

    auto normalizeNumbers = [](const std::string &raw) -> std::string {
        std::string out;
        out.reserve(raw.size());
        for (char c : raw) {
            if (c == ',' || c == '.' || std::isdigit(static_cast<unsigned char>(c))) {
                out.push_back(c == '.' ? ',' : c);
            }
        }
        // 去除多余逗号
        std::string compact;
        bool lastComma = true;
        for (char c : out) {
            if (c == ',') {
                if (!lastComma) {
                    compact.push_back(c);
                }
                lastComma = true;
            }
            else {
                compact.push_back(c);
                lastComma = false;
            }
        }
        if (!compact.empty() && compact.back() == ',') {
            compact.pop_back();
        }
        return compact;
    };

    for (const auto &ev : parsedDocument.m_voiceEvents) {
        if (ev.m_kind == VEK::EndingStart) {
            if (inEnding) {
                ParsedDocument::EndingRangeRecord rec;
                rec.m_startMeasure = startMeasure;
                rec.m_endMeasure = std::max(startMeasure, ev.m_measure - 1);
                rec.m_number = numbers;
                parsedDocument.m_endingRanges.push_back(rec);
                ++warnCount;
                std::ostringstream msg;
                msg << "Nested or consecutive ending start detected; auto-closing previous at measure " << rec.m_endMeasure;
                AddDiagnostic(parsedDocument, "JPWABC_W3901", "warning", msg.str(), openLine, 0);
            }
            inEnding = true;
            startMeasure = ev.m_measure;
            numbers.clear();
            openLine = ev.m_lineNo;
        }
        else if (ev.m_kind == VEK::EndingLabel) {
            const std::string normalized = normalizeNumbers(ev.m_text);
            if (inEnding) {
                numbers = normalized;
            }
            else {
                ++warnCount;
                std::ostringstream msg;
                msg << "Ending label '" << normalized << "' appears without an active '[' block";
                AddDiagnostic(parsedDocument, "JPWABC_W3902", "warning", msg.str(), ev.m_lineNo, ev.m_column);
            }
        }
        else if (ev.m_kind == VEK::EndingEnd) {
            if (inEnding) {
                ParsedDocument::EndingRangeRecord rec;
                rec.m_startMeasure = startMeasure;
                rec.m_endMeasure = ev.m_measure;
                rec.m_number = numbers;
                parsedDocument.m_endingRanges.push_back(rec);
                inEnding = false;
                startMeasure = 0;
                numbers.clear();
                openLine = 0;
            }
            else {
                ++warnCount;
                AddDiagnostic(parsedDocument, "JPWABC_W3903", "warning", "Ending ']' without matching '['", ev.m_lineNo, ev.m_column);
            }
        }
    }

    if (inEnding) {
        ParsedDocument::EndingRangeRecord rec;
        rec.m_startMeasure = startMeasure;
        rec.m_endMeasure = startMeasure;
        rec.m_number = numbers;
        parsedDocument.m_endingRanges.push_back(rec);
        ++warnCount;
        std::ostringstream msg;
        msg << "Unclosed ending '[' at measure " << startMeasure << "; auto-closed";
        AddDiagnostic(parsedDocument, "JPWABC_W3904", "warning", msg.str(), openLine, 0);
    }

    std::ostringstream summary;
    summary << "Ending ranges built: " << parsedDocument.m_endingRanges.size() << ", warnings=" << warnCount;
    LogDiagnosticInfo(parsedDocument, "JPWABC_I3901", summary.str());
    return true;
}

/**
 * 小节时值守恒审计：根据拍号容量核对每小节累计的四分单位时值。
 */
bool JPWABCInput::MeasureDurationAudit(ParsedDocument &parsedDocument)
{
    // 获取拍号（默认 4/4）
    int keyFifths = 0; (void)keyFifths;
    int meterCount = 4;
    int meterUnit = 4;
    const auto keyMeterIter = parsedDocument.m_titles.find("KeyAndMeters");
    if (keyMeterIter != parsedDocument.m_titles.end()) {
        int kc = 0, muCount = 0, muUnit = 0;
        if (ParseKeyAndMetersTitle(keyMeterIter->second.m_text, kc, muCount, muUnit)) {
            if (muCount > 0 && muUnit > 0) {
                meterCount = muCount;
                meterUnit = muUnit;
            }
        }
    }

    // 每小节容量（四分单位）
    const double capacityQuarter = static_cast<double>(meterCount) * (4.0 / static_cast<double>(meterUnit));
    if (!(capacityQuarter > 0.0)) {
        return true;
    }

    // 假定 ResolvedEvent 的 durationBeat 为四分单位（与当前流水线一致性假设）。
    // 若后续调整为"拍单位"，可统一乘以 beatUnitQuarter 进行换算。
    std::unordered_map<int, double> quarterByMeasure;
    std::unordered_map<int, int> measureFirstLine;
    std::unordered_map<int, int> measureLastLine;
    for (const auto &ev : parsedDocument.m_resolvedEvents) {
        if (ev.m_kind == VEK::NoteSymbol || ev.m_kind == VEK::RestSymbol || ev.m_kind == VEK::TimingControl) {
            quarterByMeasure[ev.m_measure] += ev.m_durationBeat;
            if (!measureFirstLine.contains(ev.m_measure) || ev.m_lineNo < measureFirstLine[ev.m_measure]) {
                measureFirstLine[ev.m_measure] = ev.m_lineNo;
            }
            if (!measureLastLine.contains(ev.m_measure) || ev.m_lineNo > measureLastLine[ev.m_measure]) {
                measureLastLine[ev.m_measure] = ev.m_lineNo;
            }
        }
    }

    int warnCount = 0;
    const double eps = 1e-6;
    for (const auto &kv : quarterByMeasure) {
        const int measureNo = kv.first;
        const double sumQuarter = kv.second;
        // 允许整倍数（含反复边界造成的额外对齐）；按最接近的整数倍比较
        const double ratio = (capacityQuarter > 0.0) ? (sumQuarter / capacityQuarter) : 0.0;
        const double nearest = std::round(ratio);
        const double diff = std::fabs(sumQuarter - nearest * capacityQuarter);
        if (diff > eps) {
            ++warnCount;
            std::ostringstream msg;
            msg << "Measure " << measureNo << " duration " << std::fixed << std::setprecision(6) << sumQuarter
                << "q does not match capacity " << capacityQuarter << "q (meter " << meterCount << "/" << meterUnit
                << ")";
            const int lineNo = measureFirstLine.contains(measureNo) ? measureFirstLine[measureNo] : 0;
            AddDiagnostic(parsedDocument, "JPWABC_W3601", "warning", msg.str(), lineNo, 0);
        }
    }

    std::ostringstream summary;
    summary << "MeasureDurationAudit complete: meter=" << meterCount << "/" << meterUnit << ", capacityQ="
            << capacityQuarter << ", warnings=" << warnCount;
    LogDiagnosticInfo(parsedDocument, "JPWABC_I3601", summary.str());
    return true;
}

/**
 * Beam 规划器：在固定小节与拍格上，将连续且时值<=1/8的音符编组。
 */
bool JPWABCInput::PlanBeams(ParsedDocument &parsedDocument)
{
    parsedDocument.m_beamGroups.clear();

    auto flushGroup = [&](std::vector<ParsedDocument::BeamNoteRef> &buffer, int measure) {
        if (buffer.size() >= 2) {
            ParsedDocument::BeamGroup g;
            g.m_measure = measure;
            g.m_notes = buffer;
            parsedDocument.m_beamGroups.push_back(std::move(g));
        }
        buffer.clear();
    };

    int currentMeasure = -1;
    std::vector<ParsedDocument::BeamNoteRef> buffer;
    int globalIndex = 0;
    for (const auto &ev : parsedDocument.m_resolvedEvents) {
        ++globalIndex;
        if (ev.m_kind == VEK::Barline || ev.m_kind == VEK::RepeatEnd || ev.m_kind == VEK::RepeatBoth) {
            flushGroup(buffer, currentMeasure);
            currentMeasure = -1;
            continue;
        }
        if (ev.m_kind != VEK::NoteSymbol) {
            if (ev.m_kind == VEK::RestSymbol) {
                flushGroup(buffer, currentMeasure);
                currentMeasure = -1;
            }
            continue;
        }
        const bool beamable = (ev.m_durationBeat > 0.0 && ev.m_durationBeat <= 0.5);
        if (!beamable) {
            flushGroup(buffer, currentMeasure);
            currentMeasure = -1;
            continue;
        }
        if (currentMeasure != ev.m_measure) {
            flushGroup(buffer, currentMeasure);
            currentMeasure = ev.m_measure;
        }
        ParsedDocument::BeamNoteRef ref;
        ref.m_measure = ev.m_measure;
        ref.m_eventOrder = ev.m_order;
        ref.m_globalIndex = globalIndex;
        buffer.push_back(ref);
    }
    flushGroup(buffer, currentMeasure);

    std::ostringstream msg;
    msg << "Beam planner groups=" << parsedDocument.m_beamGroups.size();
    LogDiagnosticInfo(parsedDocument, "JPWABC_I4001", msg.str());
    return true;
}

/**
 * 小节线归属落盘：由 MeasureGraph 推导各小节的左右边界索引。
 */
bool JPWABCInput::AssignBarlineOwnership(ParsedDocument &parsedDocument)
{
    int maxMeasure = 0;
    for (const auto &n : parsedDocument.m_measureGraph) {
        maxMeasure = std::max(maxMeasure, n.m_measure);
    }
    if (maxMeasure <= 0) {
        return true;
    }
    parsedDocument.m_leftBoundaryIndexByMeasure.assign(static_cast<size_t>(maxMeasure) + 1, -1);
    parsedDocument.m_rightBoundaryIndexByMeasure.assign(static_cast<size_t>(maxMeasure) + 1, -1);
    for (const auto &n : parsedDocument.m_measureGraph) {
        if (n.m_measure > 0 && n.m_measure <= maxMeasure) {
            int leftMeasure = n.m_measure;
            if (leftMeasure > 0 && leftMeasure <= maxMeasure) {
                parsedDocument.m_leftBoundaryIndexByMeasure.at(static_cast<size_t>(leftMeasure)) = n.m_leftBoundaryIndex;
            }
            parsedDocument.m_rightBoundaryIndexByMeasure.at(static_cast<size_t>(n.m_measure)) = n.m_rightBoundaryIndex;
        }
    }
    std::ostringstream msg;
    msg << "Barline ownership assigned for measures= " << maxMeasure;
    LogDiagnosticInfo(parsedDocument, "JPWABC_I4002", msg.str());
    return true;
}

bool JPWABCInput::ValidateCrossSectionSemantics(ParsedDocument &parsedDocument)
{
    // 跨节语义检查：歌词锚点、附件锚点、标题格式与字体依赖等一致性校验。
    if (parsedDocument.m_voiceEvents.empty()) {
        LogDiagnosticError(parsedDocument, "JPWABC_E4101", "Voice events are required for semantic validation");
        return false;
    }

    std::unordered_map<int, int> noteCountByMeasure;
    std::unordered_map<int, int> elementCountByMeasure;
    std::unordered_map<int, int> attachmentAddressableCountByMeasure;
    int maxMeasure = 1;
    int totalVoiceSymbolCount = 0;
    int totalElementIndexedCount = 0;
    for (const auto &event : parsedDocument.m_voiceEvents) {
        maxMeasure = std::max(maxMeasure, event.m_measure);
        if (event.m_kind == VEK::NoteSymbol || event.m_kind == VEK::RestSymbol) {
            ++noteCountByMeasure[event.m_measure];
            ++totalVoiceSymbolCount;
            attachmentAddressableCountByMeasure[event.m_measure]
                += CountAttachmentAddressableElementsInSymbol(event.m_text);
        }
    }
    for (const auto &indexed : parsedDocument.m_indexedElements) {
        if (!indexed.m_attachable) {
            continue;
        }
        ++totalElementIndexedCount;
        ++elementCountByMeasure[indexed.m_measure];
    }
    if (totalElementIndexedCount <= 0) {
        totalElementIndexedCount = totalVoiceSymbolCount;
        elementCountByMeasure = noteCountByMeasure;
    }

    for (const auto &overlay : parsedDocument.m_overlaySegments) {
        if (overlay.m_measure > maxMeasure) {
            std::ostringstream message;
            message << "Overlay segment " << overlay.m_type << "#" << overlay.m_typeIndex << " measure "
                    << overlay.m_measure << " exceeds Voice max measure " << maxMeasure;
            LogDiagnosticWarning(parsedDocument, "JPWABC_W4121", message.str(), overlay.m_lineNo, overlay.m_column);
            continue;
        }
        const int measureSymbolCount = noteCountByMeasure[overlay.m_measure];
        if (measureSymbolCount <= 0) {
            std::ostringstream message;
            message << "Overlay segment " << overlay.m_type << "#" << overlay.m_typeIndex
                    << " has no anchor note/rest in measure " << overlay.m_measure;
            LogDiagnosticWarning(parsedDocument, "JPWABC_W4122", message.str(), overlay.m_lineNo, overlay.m_column);
        }
        if (overlay.m_anchorSymbolIndex > totalVoiceSymbolCount) {
            std::ostringstream message;
            message << "Overlay segment " << overlay.m_type << "#" << overlay.m_typeIndex
                    << " anchor index " << overlay.m_anchorSymbolIndex << " exceeds Voice symbol count "
                    << totalVoiceSymbolCount;
            LogDiagnosticWarning(parsedDocument, "JPWABC_W4123", message.str(), overlay.m_lineNo, overlay.m_column);
        }
    }

    for (const auto &wordsBlock : parsedDocument.m_wordsBlocks) {
        if (wordsBlock.m_startMeasure > maxMeasure) {
            std::ostringstream message;
            message << "Words anchor measure " << wordsBlock.m_startMeasure << " exceeds Voice max measure "
                    << maxMeasure;
            LogDiagnosticWarning(parsedDocument, "JPWABC_W4101", message.str(), wordsBlock.m_prefixLineNo);
            continue;
        }
        const int noteCount = noteCountByMeasure[wordsBlock.m_startMeasure];
        if (noteCount <= 0) {
            std::ostringstream message;
            message << "Words anchor measure " << wordsBlock.m_startMeasure << " has no note/rest symbols";
            LogDiagnosticWarning(parsedDocument, "JPWABC_W4102", message.str(), wordsBlock.m_prefixLineNo);
            continue;
        }
        if (wordsBlock.m_startNote > noteCount) {
            std::ostringstream message;
            message << "Words anchor note " << wordsBlock.m_startNote << " exceeds measure " << wordsBlock.m_startMeasure
                    << " symbol count " << noteCount;
            LogDiagnosticWarning(parsedDocument, "JPWABC_W4103", message.str(), wordsBlock.m_prefixLineNo);
        }
    }

    const bool hasResolvedAttachmentBindings
        = (parsedDocument.m_attachmentBindings.size() == parsedDocument.m_attachments.size());
    if (!parsedDocument.m_attachments.empty() && !hasResolvedAttachmentBindings) {
        LogDiagnosticWarning(parsedDocument, "JPWABC_W4116",
            "Attachment bindings are incomplete, falling back to raw anchor checks");
    }
    int resolvedAttachmentCount = 0;
    for (size_t i = 0; i < parsedDocument.m_attachments.size(); ++i) {
        const auto &attachment = parsedDocument.m_attachments.at(i);
        const ParsedDocument::ResolvedAttachmentBinding *binding
            = hasResolvedAttachmentBindings ? &parsedDocument.m_attachmentBindings.at(i) : nullptr;
        if (binding && binding->m_resolved) {
            ++resolvedAttachmentCount;
            if (binding->m_resolvedMeasure > (maxMeasure + 1)) {
                std::ostringstream message;
                message << "Attachment resolved measure " << binding->m_resolvedMeasure << " exceeds Voice boundary "
                        << (maxMeasure + 1);
                LogDiagnosticWarning(parsedDocument, "JPWABC_W4113", message.str(), attachment.m_lineNo);
            }
            continue;
        }
        if (attachment.m_measure > 0) {
            if (attachment.m_measure > maxMeasure) {
                std::ostringstream message;
                message << "Attachment measure " << attachment.m_measure << " exceeds Voice max measure " << maxMeasure;
                LogDiagnosticWarning(parsedDocument, "JPWABC_W4111", message.str(), attachment.m_lineNo);
                continue;
            }
            int elementCount = elementCountByMeasure[attachment.m_measure];
            const int addressableCount = attachmentAddressableCountByMeasure[attachment.m_measure];
            if (addressableCount > elementCount) {
                elementCount = addressableCount;
            }
            if (attachment.m_note > elementCount && elementCount > 0) {
                std::ostringstream message;
                message << "Attachment note " << attachment.m_note << " exceeds measure " << attachment.m_measure
                        << " element count " << elementCount;
                LogDiagnosticWarning(parsedDocument, "JPWABC_W4112", message.str(), attachment.m_lineNo);
            }
        }
        else if (attachment.m_barlineMeasure > 0) {
            if (attachment.m_barlineMeasure > (maxMeasure + 1)) {
                std::ostringstream message;
                message << "Attachment barline measure " << attachment.m_barlineMeasure << " exceeds Voice boundary "
                        << (maxMeasure + 1);
                LogDiagnosticWarning(parsedDocument, "JPWABC_W4113", message.str(), attachment.m_lineNo);
            }
        }
        else if (attachment.m_globalIndex > 0) {
            if (attachment.m_globalIndex > totalElementIndexedCount) {
                std::ostringstream message;
                message << "Attachment global index " << attachment.m_globalIndex << " exceeds Voice elementIndex count "
                        << totalElementIndexedCount;
                LogDiagnosticWarning(parsedDocument, "JPWABC_W4114", message.str(), attachment.m_lineNo);
            }
        }
    }

    const auto keyMeterIter = parsedDocument.m_titles.find("KeyAndMeters");
    if (keyMeterIter != parsedDocument.m_titles.end()) {
        const std::string &keyMeters = keyMeterIter->second.m_text;
        if (!keyMeters.empty() && (keyMeters.front() != '{' || keyMeters.back() != '}')) {
            LogDiagnosticWarning(parsedDocument, "JPWABC_W4121", "KeyAndMeters should be wrapped by braces",
                keyMeterIter->second.m_lineNo);
        }
    }

    if (!parsedDocument.m_wordsBlocks.empty() && !parsedDocument.m_fonts.contains("Lyric")) {
        LogDiagnosticWarning(parsedDocument, "JPWABC_W4122", "Words exists but Fonts does not define Lyric usage");
    }

    std::ostringstream semanticSummary;
    semanticSummary << "Semantic validation complete: maxMeasure=" << maxMeasure
                    << ", voiceSymbols=" << totalVoiceSymbolCount << ", wordsBlocks="
                    << parsedDocument.m_wordsBlocks.size() << ", elementIndexed=" << totalElementIndexedCount
                    << ", attachments=" << parsedDocument.m_attachments.size()
                    << ", attachmentResolved=" << resolvedAttachmentCount
                    << ", diagnostics=" << parsedDocument.m_diagnostics.size();
    LogDiagnosticInfo(parsedDocument, "JPWABC_I4101", semanticSummary.str());

    return true;
}


} // namespace vrv
