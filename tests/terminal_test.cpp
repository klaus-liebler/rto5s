// Command terminal (rtos/terminal/terminal.hpp) and the pin names of the STM32H5 port.
#include "rtos/terminal/terminal.hpp"

#include <gtest/gtest.h>

#include <string>

#include "rtos/port/stm32h5/gpio.hpp"
#include "rtos/terminal/console.hpp"

namespace {

namespace term = rtos::terminal;

// a catalog as terminal_commands.hh (FirmwareBuilder.Common TerminalCatalog) generates it
namespace catalog {
enum class Command : std::uint8_t { info, out };
struct CommandInfo {
    Command id;
    std::string_view name;
    std::string_view usage;
};
inline constexpr std::array<CommandInfo, 2> commands{{
    {Command::info, "info", "info"},
    {Command::out, "out", "out [<output>] [<state>]"},
}};
}  // namespace catalog

using Out = term::Output<64>;
using Handler = term::Handler<catalog::Command, Out>;

std::string seen;  // the arguments the last handler got, joined with '|'

bool cmd_info(term::Args a, Out& o) {
    if (!a.empty()) return false;
    o.line("info %d", 42);
    return true;
}

bool cmd_out(term::Args a, Out& o) {
    seen.clear();
    for (const auto w : a) seen += std::string(w) + "|";
    o.line("out");
    return a.size() <= 2;
}

constexpr std::array handlers{Handler{catalog::Command::info, &cmd_info}, Handler{catalog::Command::out, &cmd_out}};
static_assert(term::complete(catalog::commands, handlers));
static_assert(!term::complete(catalog::commands, std::array{Handler{catalog::Command::info, &cmd_info}}));
static_assert(!term::complete(catalog::commands, std::array{Handler{catalog::Command::info, &cmd_info},
                                                            Handler{catalog::Command::info, &cmd_info}}));

std::string run(std::string_view line, bool expect_ok) {
    Out out;
    EXPECT_EQ(term::execute(line, catalog::commands, handlers, out), expect_ok) << line;
    return out.c_str();
}

TEST(Terminal, RunsTheHandlerWithTheArguments) {
    EXPECT_EQ(run("info", true), "info 42");
    EXPECT_EQ(run("  out   valve  on ", true), "out");
    EXPECT_EQ(seen, "valve|on|");
}

TEST(Terminal, EmptyLineDoesNothing) {
    EXPECT_EQ(run("", true), "");
    EXPECT_EQ(run("    ", true), "");
}

TEST(Terminal, UnknownCommand) { EXPECT_EQ(run("infox", false), "unknown command 'infox' - try help"); }

TEST(Terminal, WrongArgumentsShowTheUsage) {
    EXPECT_EQ(run("info now", false), "usage: info");
    EXPECT_EQ(run("out a b c", false), "out\nusage: out [<output>] [<state>]");
}

TEST(Terminal, TooManyWordsAreAnErrorNotCutOff) {
    EXPECT_EQ(term::max_words, 8u);
    EXPECT_EQ(run("out 1 2 3 4 5 6 7", false), "out\nusage: out [<output>] [<state>]");  // 8 words: handler decides
    seen.clear();
    EXPECT_EQ(run("out 1 2 3 4 5 6 7 8", false), "usage: out [<output>] [<state>]");  // 9: never reaches it
    EXPECT_EQ(seen, "");
}

TEST(Terminal, OutputIsCutAtItsCapacity) {
    term::Output<8> o;
    o.line("%s", "0123456789");
    o.line("more");
    EXPECT_STREQ(o.c_str(), "01234567");  // Capacity characters, nothing of the second line
}

TEST(Terminal, Numbers) {
    static_assert(term::number<int>("-12") == -12);
    static_assert(term::number<unsigned>("0x1F") == 31u);
    static_assert(!term::number<unsigned>("0x"));
    static_assert(!term::number<unsigned>(""));
    static_assert(!term::number<unsigned>("12a"));
    static_assert(!term::number<std::uint8_t>("256"));
    static_assert(term::level("on") == true && term::level("0") == false && !term::level("maybe"));
}

TEST(Terminal, RequestCutsTheLine) {
    using Request = term::Request<std::uint8_t, catalog::Command, 4>;
    const std::string_view text = "info now";
    const auto r = Request::command(3, 7, text);
    EXPECT_EQ(r.session, 3);
    EXPECT_EQ(r.request_id, 7);
    EXPECT_FALSE(r.lookup);
    EXPECT_EQ(r.text(), "info");
}

TEST(Stm32h5Gpio, PinNames) {
    namespace gpio = rtos::port::stm32h5::gpio;
    using gpio::GpioPort;
    static_assert(gpio::parse_pin("PC7") == gpio::Pin{GpioPort::C, 7});
    static_assert(gpio::parse_pin("pa15") == gpio::Pin{GpioPort::A, 15});
    static_assert(gpio::port_letter({GpioPort::H, 1}) == 'H');
    static_assert(!gpio::parse_pin("PA16"));
    static_assert(!gpio::parse_pin("PZ1"));
    static_assert(!gpio::parse_pin("PA"));
    static_assert(!gpio::parse_pin("PA1x"));
    static_assert(!gpio::parse_pin("XA1"));
    static_assert(!gpio::parse_pin("PA001"));
}

// ---- Console (console.hpp): keys in, terminal bytes out ------------------------------------------

using TestConsole = term::Console<16, 128>;

void echo_command(std::string_view line, TestConsole::Out& out, void* context) {
    ++*static_cast<int*>(context);
    out.line("ran [%.*s]", RTOS_SV(line));
    out.line("second line");
}

/// Feeds `keys` completely (taking the output after each input() as a terminal would).
std::string type(TestConsole& c, std::string_view keys) {
    std::string screen;
    auto bytes = std::as_bytes(std::span(keys.data(), keys.size()));
    for (int guard = 0; guard < 1000; ++guard) {
        const std::size_t n = c.input(bytes);
        const auto p = c.pending();
        screen.append(p.data(), p.size());
        c.consumed(p.size());
        bytes = bytes.subspan(n);
        if (bytes.empty() || c.closed()) {
            break;
        }
    }
    const auto p = c.pending();
    screen.append(p.data(), p.size());
    c.consumed(p.size());
    return screen;
}

TEST(Console, EchoesRunsAndPrompts) {
    int runs = 0;
    TestConsole c{&echo_command, &runs, "> "};
    c.start("banner");
    EXPECT_EQ(type(c, ""), "banner\r\n> ");
    EXPECT_EQ(type(c, "help\r"), "help\r\nran [help]\r\nsecond line\r\n> ");
    EXPECT_EQ(runs, 1);
}

// Two commands in one batch of keys (pasted text): input() stops after the first, its output comes
// before the second's echo.
TEST(Console, StopsAfterEachCommand) {
    int runs = 0;
    TestConsole c{&echo_command, &runs, "> "};
    c.start();
    (void)type(c, "");
    const std::string_view keys = "a\nb\n";
    const auto bytes = std::as_bytes(std::span(keys.data(), keys.size()));
    EXPECT_EQ(c.input(bytes), 2u);
    EXPECT_EQ(std::string(c.pending().data(), c.pending().size()), "a\r\nran [a]\r\nsecond line\r\n> ");
    c.consumed(c.pending().size());
    EXPECT_EQ(type(c, "b\n"), "b\r\nran [b]\r\nsecond line\r\n> ");
    EXPECT_EQ(runs, 2);
}

TEST(Console, LineEditing) {
    int runs = 0;
    TestConsole c{&echo_command, &runs, "> "};
    c.start();
    (void)type(c, "");
    EXPECT_EQ(type(c, "ab\x7f" "c\r\n"), "ab\b \bc\r\nran [ac]\r\nsecond line\r\n> ");  // CR LF: one Enter
    EXPECT_EQ(type(c, "x\x03"), "x^C\r\n> ");
    EXPECT_EQ(type(c, "\x1b[A\x1bOB\r"), "\r\n> ");  // cursor keys skipped, empty line
    EXPECT_EQ(type(c, "\b"), "");                       // nothing to erase
    EXPECT_EQ(type(c, "0123456789abcdefX\r").substr(16, 1), "\a");  // the 17th character is refused
    EXPECT_EQ(runs, 2);
}

TEST(Console, ExitAndCtrlDClose) {
    int runs = 0;
    TestConsole c{&echo_command, &runs, "> "};
    c.start();
    (void)type(c, "exit\r");
    EXPECT_TRUE(c.closed());
    c.start();
    (void)type(c, "a\x04");
    EXPECT_FALSE(c.closed()) << "Ctrl-D only on an empty line";
    (void)type(c, "\x7f\x04");
    EXPECT_TRUE(c.closed());
    EXPECT_EQ(runs, 0);
}

// A command's output fills its Output (128) with line breaks only: every LF becomes CR LF, nothing
// is lost or overruns the console's buffer.
TEST(Console, LongOutputFits) {
    TestConsole c{[](std::string_view, TestConsole::Out& out, void*) {
                      for (int i = 0; i < 200; ++i) {
                          out.line("%s", "");
                      }
                  },
                  nullptr, "> "};
    c.start();
    (void)type(c, "");
    const std::string s = type(c, "x\r");
    EXPECT_EQ(s.substr(0, 3), "x\r\n");
    EXPECT_EQ(s.substr(s.size() - 2), "> ");
    EXPECT_EQ(std::count(s.begin(), s.end(), '\n'), std::count(s.begin(), s.end(), '\r'));
}

}  // namespace
