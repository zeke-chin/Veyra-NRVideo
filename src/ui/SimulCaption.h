// SPDX-License-Identifier: GPL-3.0-only
#pragma once
// Turns Hy-SimulMT's incremental output (docs/HY_SIMULMT_LIVE_TRANSLATION_PLAN_2026-11-28.md)
// into the one translated line and one original line the live overlay shows.
// Portable C++ (no Qt), so the line rules are testable.
//  - translated text is appended; a line ends after 。！？!? (closing quotes stay on it) or
//    when it would take more than about two overlay lines, preferring a break after ，、；：;
//  - the next line replaces a finished one once that has been up holdMs; only one finished
//    line waits behind the shown one, so a burst never builds a backlog;
//  - fadeMs without new output takes everything down;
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
    static constexpr int64_t holdMs = 1200;
    static constexpr size_t maxLineUnits = 88;    // CJK counts 2, other characters 1
    static constexpr size_t maxSourceUnits = 110;
    static constexpr size_t maxSourceBuffer = 4096;

    struct View {
        std::u16string original;
        std::u16string translated;
    };

    // New output from one chunk/flush event at `now` (ms). True if the view changed.
    bool append(std::u16string_view text, std::u16string_view source, int64_t now) {
        if (text.empty() && source.empty()) return false;
        if (!visible_) {
            visible_ = true;
            shownAt_ = now;
        }
        lastOutputAt_ = now;
        buffer_.append(text);
        appendSource(source);
        advance(now);
        return true;
    }
    // source_text_full: the server corrected the source so far.
    bool replaceSource(std::u16string_view full) {
        source_.assign(full);
        trimSource();
        return visible_;
    }
    // Promotes a waiting line or fades out. True if the view changed.
    bool tick(int64_t now) {
        if (!visible_) return false;
        if (now - lastOutputAt_ >= fadeMs) return clear();
        return advance(now);
    }
    // A new server session: its first output starts a new line; nothing shown is changed.
    void breakLine() {
        if (lineStart_ < buffer_.size()) breakAt_ = buffer_.size();
    }
    bool clear() {
        const bool was = visible_;
        buffer_.clear();
        source_.clear();
        lineStart_ = 0;
        breakAt_ = npos;
        visible_ = false;
        return was;
    }
    View view() const {
        if (!visible_) return {};
        return {sourceTail(), trim(std::u16string_view(buffer_).substr(lineStart_, lineEnd(lineStart_).end - lineStart_))};
    }

private:
    static constexpr size_t npos = std::u16string::npos;
    struct End {
        size_t end = 0;
        bool complete = false;
    };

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

    // Where the line starting at `start` ends, and whether it is finished.
    End lineEnd(size_t start) const {
        size_t width = 0, soft = npos;
        for (size_t i = start; i < buffer_.size(); ++i) {
            if (i == breakAt_ && i > start) return {i, true};
            const char16_t c = buffer_[i];
            width += units(c);
            if (width > maxLineUnits && i > start) {
                size_t at = soft != npos ? soft : i;
                // Never split a surrogate pair.
                if (at < buffer_.size() && buffer_[at] >= 0xDC00 && buffer_[at] <= 0xDFFF && at > start + 1) --at;
                return {at, true};
            }
            if (sentenceEnd(c)) {
                size_t end = i + 1;
                while (end < buffer_.size() && closing(buffer_[end])) ++end;
                return {end, true};
            }
            if (softBreak(c) && width * 2 > maxLineUnits) soft = i + 1;
        }
        return {buffer_.size(), false};
    }

    static size_t skipSpace(const std::u16string& text, size_t at) {
        while (at < text.size() && space(text[at])) ++at;
        return at;
    }

    bool advance(int64_t now) {
        bool moved = false;
        for (;;) {
            const auto shown = lineEnd(lineStart_);
            if (!shown.complete) break;
            const size_t next = skipSpace(buffer_, shown.end);
            if (next >= buffer_.size()) break; // nothing after the finished line yet
            // More than one finished line behind the shown one: go to the newest at once.
            const bool backlog = lineEnd(next).complete && skipSpace(buffer_, lineEnd(next).end) < buffer_.size();
            if (!backlog && now - shownAt_ < holdMs) break;
            if (breakAt_ != npos && breakAt_ <= next) breakAt_ = npos;
            lineStart_ = next;
            shownAt_ = now;
            moved = true;
        }
        if (lineStart_ > 0) {
            buffer_.erase(0, lineStart_);
            if (breakAt_ != npos) breakAt_ = breakAt_ >= lineStart_ ? breakAt_ - lineStart_ : npos;
            lineStart_ = 0;
        }
        return moved;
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
    size_t lineStart_ = 0, breakAt_ = npos;
    int64_t shownAt_ = 0, lastOutputAt_ = 0;
    bool visible_ = false;
};

} // namespace veyra::ui
