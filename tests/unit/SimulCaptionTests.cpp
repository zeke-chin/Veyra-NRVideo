// Hy-SimulMT live translation: how incremental output becomes overlay lines
// (src/ui/SimulCaption.h) and the WebSocket framing (src/ui/SimulWsCodec.h).
#include "../../src/ui/SimulCaption.h"
#include "../../src/ui/SimulWsCodec.h"

#include <cstdio>
#include <string>

using veyra::ui::SimulCaption;
namespace ws = veyra::ui::ws;

namespace {
int failures = 0;
void check(bool passed, const char* name) {
    std::printf("%s %s\n", passed ? "PASS" : "FAIL", name);
    if (!passed) ++failures;
}

void captionCases() {
    {
        SimulCaption c;
        check(!c.append(u"", u"", 0), "empty output changes nothing");
        c.append(u"大家", u"good morning", 0);
        c.append(u"早上好", u" everyone", 800);
        const auto v = c.view();
        check(v.translated == u"大家早上好" && v.original == u"good morning everyone", "increments append");
    }
    {
        SimulCaption c;
        c.append(u"大家早上好。今天", u"", 0);
        check(c.view().translated == u"大家早上好。", "finished line held while the next one starts");
        c.tick(SimulCaption::holdMs - 1);
        check(c.view().translated == u"大家早上好。", "still held before holdMs");
        c.tick(SimulCaption::holdMs);
        check(c.view().translated == u"今天", "next line replaces it after holdMs");
    }
    {
        SimulCaption c;
        c.append(u"他说", u"", 0);
        c.append(u"：“走吧！”然后", u"", 100);
        check(c.view().translated == u"他说：“走吧！”", "closing quote stays on the finished line");
    }
    {
        SimulCaption c;
        c.append(u"一。", u"", 0);
        c.append(u"二。", u"", 100);
        c.append(u"三。四", u"", 200);
        check(c.view().translated == u"三。", "a burst skips to the newest finished line, no backlog");
    }
    {
        SimulCaption c;
        c.append(u"好的", u"ok", 0);
        check(!c.tick(SimulCaption::fadeMs - 1) && !c.view().translated.empty(), "visible before fade");
        check(c.tick(SimulCaption::fadeMs) && c.view().translated.empty() && c.view().original.empty(),
              "fades after fadeMs without output");
        c.append(u"新的", u"", SimulCaption::fadeMs + 10);
        check(c.view().translated == u"新的", "after a fade the next output starts fresh");
    }
    {
        SimulCaption c;
        std::u16string longLine;
        for (int i = 0; i < 30; ++i) longLine += u"字";
        longLine += u"，";
        for (int i = 0; i < 30; ++i) longLine += u"词";
        c.append(longLine, u"", 0);
        const auto shown = c.view().translated;
        check(shown.size() == 31 && shown.back() == u'，', "a long line breaks after a comma past half width");
        c.tick(SimulCaption::holdMs);
        check(c.view().translated == longLine.substr(31), "remainder becomes the next line");
    }
    {
        SimulCaption c;
        std::u16string run(120, u'字');
        c.append(run, u"", 0);
        check(c.view().translated.size() == SimulCaption::maxLineUnits / 2, "hard break at two lines without punctuation");
    }
    {
        SimulCaption c;
        c.append(u"你好", u"helo wrld", 0);
        c.replaceSource(u"hello world");
        c.append(u"世界", u" again", 100);
        check(c.view().original == u"hello world again" && c.view().translated == u"你好世界",
              "source_text_full replaces the source, translation untouched");
    }
    {
        SimulCaption c;
        c.append(u"前一个会话", u"", 0);
        c.breakLine();
        c.append(u"新会话", u"", 2000);
        check(c.view().translated == u"新会话", "a new session starts a new line");
    }
    {
        SimulCaption c;
        std::u16string source;
        for (int i = 0; i < 40; ++i) source += u"word ";
        c.append(u"字", source, 0);
        const auto original = c.view().original;
        check(original.size() <= SimulCaption::maxSourceUnits && original.substr(0, 4) == u"word",
              "original keeps the tail, starting at a word");
    }
}

std::string serverFrame(uint8_t first, const std::string& payload) {
    std::string out(1, char(first));
    if (payload.size() < 126) out.push_back(char(payload.size()));
    else { out.push_back(char(126)); out.push_back(char(payload.size() >> 8)); out.push_back(char(payload.size())); }
    return out + payload;
}

void codecCases() {
    {
        const std::string payload(300, 'x');
        const auto frame = ws::clientFrame(ws::Binary, payload, 0x11223344);
        check(uint8_t(frame[0]) == 0x82 && uint8_t(frame[1]) == (0x80 | 126) && frame.size() == 4 + 4 + 300,
              "client frame: fin, binary, masked, 16-bit length");
        // A client frame read back through the reader (which accepts masked input) is unchanged.
        ws::FrameReader reader;
        reader.feed(frame);
        ws::FrameReader::Message m;
        std::string error;
        check(reader.next(m, error) == ws::FrameReader::Result::Message && m.opcode == ws::Binary && m.payload == payload,
              "mask round trip");
    }
    {
        const auto frame = ws::clientFrame(ws::Binary, std::string(70000, 'a'), 1);
        check(uint8_t(frame[1]) == (0x80 | 127) && frame.size() == 2 + 8 + 4 + 70000, "64-bit length");
    }
    {
        ws::FrameReader reader;
        const auto all = serverFrame(0x81, R"({"event":"ready"})");
        reader.feed(all.substr(0, 5));
        ws::FrameReader::Message m;
        std::string error;
        check(reader.next(m, error) == ws::FrameReader::Result::NeedMore, "partial frame waits");
        reader.feed(all.substr(5));
        check(reader.next(m, error) == ws::FrameReader::Result::Message && m.opcode == ws::Text &&
              m.payload == R"({"event":"ready"})", "text frame completes");
    }
    {
        ws::FrameReader reader;
        reader.feed(serverFrame(0x01, "{\"a\":"));
        reader.feed(serverFrame(0x89, "hi"));  // ping in the middle
        reader.feed(serverFrame(0x80, "1}"));
        ws::FrameReader::Message m;
        std::string error;
        const bool ping = reader.next(m, error) == ws::FrameReader::Result::Message && m.opcode == ws::Ping && m.payload == "hi";
        const bool text = reader.next(m, error) == ws::FrameReader::Result::Message && m.opcode == ws::Text && m.payload == "{\"a\":1}";
        check(ping && text, "fragmented message with an interleaved ping");
    }
    {
        ws::FrameReader reader(1024);
        reader.feed(serverFrame(0x82, std::string(2000, 'z')));
        ws::FrameReader::Message m;
        std::string error;
        check(reader.next(m, error) == ws::FrameReader::Result::Error, "oversized message rejected");
    }
    {
        ws::FrameReader reader;
        reader.feed(serverFrame(0x80, "x"));
        ws::FrameReader::Message m;
        std::string error;
        check(reader.next(m, error) == ws::FrameReader::Result::Error, "continuation without a start rejected");
    }
}
}

int main() {
    captionCases();
    codecCases();
    std::printf("%s\n", failures ? "FAILED" : "ALL PASSED");
    return failures ? 1 : 0;
}
