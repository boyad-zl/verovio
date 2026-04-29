/////////////////////////////////////////////////////////////////////////////
// Name:        iojpwabc.h
// Author:      Verovio contributors
// Created:     2026
// Copyright (c) Authors and others. All rights reserved.
/////////////////////////////////////////////////////////////////////////////

#ifndef __VRV_IOJPWABC_H__
#define __VRV_IOJPWABC_H__

#include <map>
#include <string>
#include <vector>

#include "iobase.h"

namespace vrv {

/**
 * @brief 语音事件类型枚举，替代 ParsedVoiceEvent / ResolvedEvent / IndexedElement 中的字符串 m_kind 字段。
 */
enum class VoiceEventKind {
    Unknown = 0,
    Barline,
    RepeatStart,
    RepeatEnd,
    RepeatBoth,
    TupletStart,
    GracePrefix,
    GraceSuffix,
    OverlaySegment,
    Control,
    TimingControl,
    LineBreakDirective,
    Directive,
    Group,
    EndingStart,
    EndingEnd,
    EndingLabel,
    MeterDirective,
    NoteSymbol,
    RestSymbol,
    OtherSymbol,
    Marker
};

class JPWABCInput : public Input {
public:
    JPWABCInput(Doc *doc);
    virtual ~JPWABCInput();

    bool Import(const std::string &data) override;

    // 前置声明，具体定义见 ParsedDocument 之后
    class DurationResolver;

private:
    struct SectionInfo {
        std::string m_name;
        int m_startLine = 0;
        int m_endLine = 0;
    };

    struct SectionBlock {
        std::string m_name;
        int m_startLine = 0;
        int m_endLine = 0;
        std::vector<std::string> m_rawLines;
        std::vector<std::string> m_nonEmptyLines;
    };

    struct ParsedDocument {
        struct ParsedOption {
            std::string m_name;
            std::vector<std::string> m_values;
            int m_lineNo = 0;
        };

        struct ParsedFont {
            std::string m_usage;
            std::string m_family;
            double m_size = 0.0;
            bool m_bold = false;
            bool m_italic = false;
            bool m_underline = false;
            int m_lineNo = 0;
        };

        struct ParsedTitle {
            std::string m_name;
            std::string m_text;
            std::vector<double> m_numbers;
            int m_lineNo = 0;
        };

        struct ParsedWordsBlock {
            int m_verseIndex = 0;
            bool m_hasVerseRange = false;
            int m_verseEndIndex = 0;
            bool m_hasWordStyle = false;
            bool m_showVerseIndex = false;
            bool m_enableExtraSpacing = false;
            double m_extraSpacingFactor = 0.0;
            int m_startMeasure = 0;
            int m_startNote = 0;
            int m_prefixLineNo = 0;
            std::vector<std::string> m_lyricLines;
            std::vector<std::vector<std::string>> m_lyricUnits;
        };

        struct ParsedAttachment {
            std::string m_type;
            std::string m_anchorToken;
            int m_measure = 0;
            int m_note = 0;
            int m_barlineMeasure = 0;
            int m_globalIndex = 0;
            double m_offsetX = 0.0;
            double m_offsetY = 0.0;
            std::vector<std::string> m_values;
            int m_lineNo = 0;
        };

        struct ParsedPageSymbol {
            std::string m_type;
            int m_pageIndex = 0;
            double m_pageX = 0.0;
            double m_pageY = 0.0;
            std::vector<std::string> m_values;
            int m_lineNo = 0;
        };

        /**
         * @brief 小节线扫描结果（M3）：基于原始 Voice 行扫描得到的边界。
         */
        struct BarlineBoundary {
            std::string m_kind;
            std::string m_text;
            int m_lineNo = 0;
            int m_column = 0;
        };

        struct ParsedVoiceToken {
            std::string m_kind;
            std::string m_text;
            int m_lineNo = 0;
            int m_column = 0;
            int m_tokenIndex = 0;
            int m_chunkIndex = -1;
        };

        struct ParsedVoiceChunk {
            int m_chunkIndex = 0;
            int m_lineNo = 0;
            int m_startColumn = 0;
            int m_endColumn = 0;
            std::string m_text;
            std::vector<int> m_tokenIndexes;
        };

        struct ParsedVoiceLine {
            int m_lineNo = 0;
            std::vector<ParsedVoiceToken> m_tokens;
            std::vector<ParsedVoiceChunk> m_chunks;
        };

        struct ParsedVoiceEvent {
            VoiceEventKind m_kind = VoiceEventKind::Unknown;
            std::string m_text;
            int m_lineNo = 0;
            int m_column = 0;
            int m_measure = 1;
            int m_staff = 1;
            int m_order = 0;
            double m_timeStart = 0.0;
            double m_timeDuration = 0.0;
            double m_timeEnd = 0.0;
        };

        /**
         * @brief 规范化后的事件结构，包含统一的时值与拍位信息。
         */
        struct ResolvedEvent {
            VoiceEventKind m_kind = VoiceEventKind::Unknown;
            std::string m_text;
            int m_lineNo = 0;
            int m_column = 0;
            int m_measure = 1;
            int m_staff = 1;
            int m_order = 0;
            double m_startBeat = 0.0;
            double m_durationBeat = 0.0;
            double m_endBeat = 0.0;
        };

        /**
         * @brief 小节图节点（M4）：仅记录左右边界索引与小节号。
         */
        struct MeasureGraphNode {
            int m_measure = 1;
            int m_leftBoundaryIndex = -1;
            int m_rightBoundaryIndex = -1;
        };

        /**
         * @brief Ending 区间记录（M5）：从锚点推导出的区间。
         */
        struct EndingRangeRecord {
            int m_startMeasure = 0;
            int m_endMeasure = 0;
            std::string m_number;
        };

        /**
         * @brief Beam 规划结果（M6）：基于固定小节与拍格的后置分组。
         */
        struct BeamNoteRef {
            int m_measure = 0;
            int m_eventOrder = 0;
            int m_globalIndex = 0;
        };
        struct BeamGroup {
            int m_measure = 0;
            std::vector<BeamNoteRef> m_notes;
        };

        struct IndexedElement {
            int m_elementIndex = 0;
            VoiceEventKind m_kind = VoiceEventKind::Unknown;
            int m_lineNo = 0;
            int m_column = 0;
            int m_measure = 0;
            int m_order = 0;
            int m_chunkIndex = -1;
            int m_tokenIndex = -1;
            int m_atomIndex = -1;
            bool m_attachable = false;
        };

        struct ParsedOverlaySegment {
            std::string m_type;
            int m_typeIndex = 0;
            std::string m_rawText;
            int m_lineNo = 0;
            int m_column = 0;
            int m_measure = 1;
            int m_order = 0;
            int m_anchorSymbolIndex = 0;
        };

        struct ResolvedAttachmentBinding {
            int m_attachmentOrdinal = -1;
            int m_lineNo = 0;
            int m_resolvedElementIndex = 0;
            int m_resolvedMeasure = 0;
            std::string m_source;
            bool m_resolved = false;
        };

        struct DiagnosticRecord {
            std::string m_code;
            std::string m_severity;
            std::string m_message;
            int m_lineNo = 0;
            int m_column = 0;
        };

        std::map<std::string, SectionBlock> m_sections;
        std::map<std::string, ParsedOption> m_options;
        std::map<std::string, ParsedFont> m_fonts;
        std::map<std::string, ParsedTitle> m_titles;
        std::vector<ParsedWordsBlock> m_wordsBlocks;
        std::vector<ParsedAttachment> m_attachments;
        std::vector<ParsedPageSymbol> m_pageSymbols;
        std::vector<ParsedVoiceLine> m_voiceLines;
        std::vector<ParsedVoiceChunk> m_voiceChunks;
        std::vector<ParsedVoiceEvent> m_voiceEvents;
        std::vector<IndexedElement> m_indexedElements;
        std::vector<ResolvedEvent> m_resolvedEvents;
        std::vector<BarlineBoundary> m_barlineBoundaries;
        std::vector<MeasureGraphNode> m_measureGraph;
        std::vector<EndingRangeRecord> m_endingRanges;
        std::vector<BeamGroup> m_beamGroups;
        std::vector<int> m_leftBoundaryIndexByMeasure;
        std::vector<int> m_rightBoundaryIndexByMeasure;
        std::vector<ParsedOverlaySegment> m_overlaySegments;
        std::vector<ResolvedAttachmentBinding> m_attachmentBindings;
        std::vector<DiagnosticRecord> m_diagnostics;
        int m_r8BeatCuts = 0;
        int m_r8BeatCutPredict = 0;
        int m_r8Dotted = 0;
        int m_r8BeatCutSuppressedTuplet = 0;
        int m_r8BeatCutSuppressedTie = 0;
    };

    /**
     * @brief 将 ParsedVoiceEvent 归一化为 ResolvedEvent（M1：时值统一解析层）。
     * @param parsedDocument 输入/输出文档 IR，结果写入 m_resolvedEvents
     * @return 成功返回 true；失败返回 false 并写入诊断信息
     */
    bool ResolveDurations(ParsedDocument &parsedDocument);

public:
    /**
     * @brief 时值解析策略接口，负责将 ParsedVoiceEvent 解析为规范化的 ResolvedEvent。
     *
     * 该接口用于解耦时值推断逻辑，便于替换与单元测试。实现应保证对同一输入具有确定性。
     */
    class DurationResolver {
    public:
        virtual ~DurationResolver() = default;
        /**
         * @brief 重置解析器内部状态。
         */
        virtual void Reset() = 0;
        /**
         * @brief 解析单个事件的时值与拍位。
         * @param in  输入的语法事件（ParsedVoiceEvent）
         * @param out 输出的规范事件（ResolvedEvent）
         * @return 成功返回 true，失败返回 false 并应在外层记录诊断信息
         */
        virtual bool Resolve(const ParsedDocument::ParsedVoiceEvent &in, ParsedDocument::ResolvedEvent &out) = 0;
    };

    /**
     * @brief 小节时值守恒审计（M2）：按拍号容量对账每小节累计时值。
     *
     * 从标题 KeyAndMeters 中获取拍号（默认为 4/4），计算每小节容量（以四分音符为单位），
     * 对 m_resolvedEvents 分小节累计时值（同样按四分单位）并与容量对账。
     * 若超差超过阈值，输出诊断记录但不终止导入流程。
     *
     * 诊断代码：
     * - JPWABC_W3601: 小节时值与拍号容量不一致
     *
     * @param parsedDocument 输入/输出文档 IR
     * @return 始终返回 true（仅记录告警，不阻断流程）
     */
    bool MeasureDurationAudit(ParsedDocument &parsedDocument);

    /**
     * @brief BarlineScanner（M3）：在语法岛跳过的条件下对 .Voice 原始行进行最长匹配扫描。
     *
     * 扫描对象：|、|:、:|、:|:、||、|]、||/ 等复合小节线，支持跳过 {} / [] / $() 语法岛内容。
     * 输出：parsedDocument.m_barlineBoundaries（按行序累积，记录 kind/text/line/column）。
     *
     * @param parsedDocument 输入/输出文档 IR
     * @return 成功返回 true；失败返回 false 并写入诊断信息
     */
    bool ScanBarlineBoundaries(ParsedDocument &parsedDocument);

    /**
     * @brief MeasurePartitioner（M4）：基于 BarlineBoundary 构建 MeasureGraph。
     *
     * 仅使用扫描到的边界顺序构建固定小节图：遇到 barline/repeat_end/repeat_both 结束当前小节，
     * 遇到 repeat_start/repeat_both 作为下一小节的左边界。保证至少一个小节节点存在。
     *
     * @param parsedDocument 输入/输出文档 IR
     * @return 成功返回 true；失败返回 false 并写入诊断信息
     */
    bool BuildMeasureGraph(ParsedDocument &parsedDocument);

    /**
     * @brief Ending 锚点区间化（M5）：基于 MeasureGraph 与 ending_start/ending_end/ending_label 生成区间。
     *
     * 规则：遇到 '[' 开始区间，']' 结束区间；在区间内遇到 ending_label 记录编号集合（支持 1 或 1,2）。
     * 边界与 MeasureGraph 小节对应，start/end 采用事件所在小节的包含式定义。
     * 不阻断流程，对不配对或无标签情况发出诊断告警。
     *
     * @param parsedDocument 输入/输出文档 IR
     * @return 成功返回 true；失败返回 false 并写入诊断信息
     */
    bool BuildEndingRanges(ParsedDocument &parsedDocument);

    /**
     * @brief Beam 规划器（M6）：在固定小节与拍格上规划 Beam 分组。
     *
     * 策略（初版）：同一小节内，连续且时值<=1/8（四分单位<=0.5）的 note_symbol 组成一组；
     * 单个音符不形成 beam；不跨小节、不跨休止/结构事件。
     *
     * @param parsedDocument 输入/输出文档 IR
     * @return 成功返回 true；失败返回 false 并写入诊断信息
     */
    bool PlanBeams(ParsedDocument &parsedDocument);

    /**
     * @brief 小节线归属落盘（M7）：由 MeasureGraph 推导每小节 left/right 的边界索引。
     *
     * 输出：m_leftBoundaryIndexByMeasure / m_rightBoundaryIndexByMeasure（1-based 小节索引，-1 表示无）。
     *
     * @param parsedDocument 输入/输出文档 IR
     * @return 始终返回 true（仅归档，不阻断流程）
     */
    bool AssignBarlineOwnership(ParsedDocument &parsedDocument);

    bool Preprocess(const std::string &data, std::string &output, std::vector<int> &lineMap);
    bool ScanSections(const std::vector<std::string> &lines, std::vector<SectionInfo> &sections);
    bool BuildIntermediateRepresentation(const std::vector<std::string> &lines, const std::vector<SectionInfo> &sections,
        ParsedDocument &parsedDocument);
    bool ParseOptionsSection(ParsedDocument &parsedDocument);
    bool ParseFontsSection(ParsedDocument &parsedDocument);
    bool ParseTitleSection(ParsedDocument &parsedDocument);
    bool ParseWordsSection(ParsedDocument &parsedDocument);
    bool ParseAttachmentsSection(ParsedDocument &parsedDocument);
    bool ParsePageSection(ParsedDocument &parsedDocument);
    bool ParseVoiceSection(ParsedDocument &parsedDocument);
    /**
     * @brief 在主语法层按空白切分 Voice 片段并建立 chunk 与 token 映射。
     */
    bool BuildVoiceChunkIndex(ParsedDocument &parsedDocument);
    bool ParseVoiceEvents(ParsedDocument &parsedDocument);
    /**
     * @brief 为可绑定 Voice 元素构建稳定索引（elementIndex）。
     */
    bool BuildVoiceElementIndex(ParsedDocument &parsedDocument);
    /**
     * @brief 基于 elementIndex 对 Attachments 做后置绑定归约（不做导出分配）。
     */
    bool ResolveAttachmentBindingsByElementIndex(ParsedDocument &parsedDocument);
    bool ValidateCrossSectionSemantics(ParsedDocument &parsedDocument);
    bool BuildMinimalDoc();
    /**
     * @brief 基于语义产物的纯映射导出（M8）：不做导出期修补。
     *
     * 当前实现骨架：创建小节与左右小节线，后续将映射音符/休止、Beam 与 Ending。
     * 默认不启用（保持兼容），仅用于后续阶段切换验证。
     */
    bool BuildDocFromSemanticGraph();

    std::vector<int> m_lineMap;
    std::vector<SectionInfo> m_sections;
    ParsedDocument m_parsedDocument;
    bool m_useSemanticExport = false;
    // JPWord 解析日志开关：true 时输出各阶段的 Info 级别解析日志（默认关闭）。
    // 设为 true 可在调试时查看 Voice/Words/Attachment 等各节的解析进度与统计信息。
    bool m_parseLog = false;
};

} // namespace vrv

#endif
