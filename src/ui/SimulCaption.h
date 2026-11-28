// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Turns Hy-SimulMT's incremental output (docs/HY_SIMULMT_LIVE_TRANSLATION_PLAN_2026-11-28.md)
// into the one translated line and one original line the live overlay shows.
// Portable C++ (no Qt), so the line rules are testable.
//  - both lines roll: new text is appended and the line shows the newest maxLineUnits of the
//    translation (about two overlay lines), so the previous sentence stays up while the next
//    one streams in. When the tail has to be cut, it starts after a sentence end (。！？!? and
//    closing quotes), else after ，、；：, else at a character;
//  - fadeMs without new output takes everything down;
//  - a new server session (breakLine) starts the translation afresh on its first text, so
//    fragments of two sessions are never joined into one sentence;
//  - the original is the tail of this session's source text; source_text_full replaces the
//    source buffer and never rewrites translated text already shown.
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace veyra::ui {

class SimulCaption {
public:
    static constexpr int64_t fadeMs = 4000;
    static constexpr size_t maxLineUnits = 88;    // CJK counts 2, other characters 1
    static constexpr size_t maxSourceUnits = 110;
    static constexpr size_t maxSourceBuffer = 4096;
    static constexpr size_t maxTextBuffer = 1024;

    struct View {
        std::u16string original;
        std::u16string translated;
    };

    // New output from one chunk/flush event at `now` (ms). True if the view changed.
    bool append(std::u16string_view text, std::u16string_view source, int64_t now) {
        if (text.empty() && source.empty()) return false;
        visible_ = true;
        lastOutputAt_ = now;
        if (!text.empty()) {
            if (fresh_) buffer_.clear();
            fresh_ = false;
            buffer_.append(text);
            if (buffer_.size() > maxTextBuffer) {
                size_t cut = buffer_.size() - maxTextBuffer;
                if (low(buffer_[cut])) ++cut;
                buffer_.erase(0, cut);
            }
        }
        appendSource(source);
        return true;
    }
    // source_text_full: the server corrected the source so far.
    bool replaceSource(std::u16string_view full) {
        source_.assign(full);
        trimSource();
        return visible_;
    }
    // Fades out. True if the view changed.
    bool tick(int64_t now) {
        if (!visible_) return false;
        if (now - lastOutputAt_ >= fadeMs) return clear();
        return false;
    }
    // A new server session: its first text replaces the translation shown so far.
    void breakLine() { fresh_ = !buffer_.empty(); }
    bool clear() {
        const bool was = visible_;
        buffer_.clear();
        source_.clear();
        fresh_ = false;
        visible_ = false;
        return was;
    }
    View view() const {
        if (!visible_) return {};
        return {sourceTail(), translatedTail()};
    }

private:
    static constexpr size_t npos = std::u16string::npos;

    static bool low(char16_t c) { return c >= 0xDC00 && c <= 0xDFFF; }
    static size_t units(char16_t c) { return c >= 0x2E80 && !(c >= 0xD800 && c <= 0xDFFF) ? 2 : 1; }
    static bool sentenceEnd(char16_t c) { return c == u'。' || c == u'！' || c == u'？' || c == u'!' || c == u'?'; }
    static bool closing(char16_t c) {
        return c == u'”' || c == u'’' || c == u'」' || c == u'』' || c == u'）' || c == u')' || c == u'"';
    }
    static bool softBreak(char16_t c) { return c == u'，' || c == u'、' || c == u'；' || c == u'：' || c == u','; }
    static bool space(char16_t c) { return c == u' ' || c == u'\t' || c == u'\n' || c == u'\r' || c == u'　'; }

    static std::u16string trim(std::u16string_view text) {
        while (!text.empty() && space(text.front())) text.remove_prefix(1);
        while (!text.empty() && space(text.back())) text.remove_suffix(1);
        return std::u16string(text);
    }

    // The newest text that fits maxLineUnits, starting at the best boundary inside it.
    std::u16string translatedTail() const {
        size_t width = 0, begin = buffer_.size();
        while (begin > 0 && width + units(buffer_[begin - 1]) <= maxLineUnits) width += units(buffer_[--begin]);
        if (begin > 0) {
            if (low(buffer_[begin]) && begin + 1 < buffer_.size()) ++begin; // never start inside a pair
            size_t sentence = npos, soft = npos;
            for (size_t i = begin; i + 1 < buffer_.size(); ++i) {
                if (sentenceEnd(buffer_[i])) {
                    size_t after = i + 1;
                    while (after < buffer_.size() && closing(buffer_[after])) ++after;
                    if (after < buffer_.size()) { sentence = after; break; }
                } else if (soft == npos && softBreak(buffer_[i])) {
                    soft = i + 1;
                }
            }
            if (sentence != npos) begin = sentence;
            else if (soft != npos) begin = soft;
        }
        return trim(std::u16string_view(buffer_).substr(begin));
    }

    void appendSource(std::u16string_view source) {
        source_.append(source);
        trimSource();
    }
    void trimSource() {
        if (source_.size() > maxSourceBuffer) source_.erase(0, source_.size() - maxSourceBuffer);
    }
    std::u16string sourceTail() const {
        size_t width = 0, begin = source_.size();
        while (begin > 0 && width + units(source_[begin - 1]) <= maxSourceUnits) width += units(source_[--begin]);
        if (begin > 0) {
            // Start at a word, not in the middle of one.
            const size_t word = source_.find(u' ', begin);
            if (word != npos && word + 1 < source_.size()) begin = word + 1;
        }
        return trim(std::u16string_view(source_).substr(begin));
    }

    std::u16string buffer_, source_;
    int64_t lastOutputAt_ = 0;
    bool visible_ = false, fresh_ = false;
};

} // namespace veyra::ui
