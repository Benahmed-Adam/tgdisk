#include "panel.hpp"

#include <algorithm>
#include <string_view>
#include <utility>

namespace tgdisk {

namespace {
constexpr std::string_view take_over = "choose \"Take over\"";
}

std::string name_buttons(std::string text) {
    // The longest first: some contain the start of others.
    constexpr std::pair<std::string_view, std::string_view> names[] = {
        {"Run \"tgdisk unmount\", then \"tgdisk login\"", "Choose \"Log in\" to add it"},
        {"run \"tgdisk login\" again", "choose \"Log in\""},
        {"run \"tgdisk login\"", "choose \"Log in\""},
        {"run \"tgdisk takeover\" here", take_over},
        {"run \"tgdisk unlock\"", "choose \"Unlock\""},
        {"run \"tgdisk create\"", "choose \"New disk\""},
        {"with \"tgdisk set\"", "with \"Change\""},
        {"\"tgdisk set\" makes", "\"Change\" makes"},
    };
    for (const auto& [command, button] : names)
        for (auto at = text.find(command); at != text.npos; at = text.find(command, at + button.size()))
            text.replace(at, command.size(), button);
    return text;
}

std::string last_lines(std::string text, std::size_t limit) {
    text.erase(text.find_last_not_of('\n') + 1);
    if (text.size() <= limit) return text;
    auto start = text.size() - limit;
    if (const auto line = text.find('\n', start - 1); line != text.npos) start = line + 1;
    while (start < text.size() && (text[start] & 0xC0) == 0x80) ++start;  // inside a character, in UTF-8
    return text.substr(start);
}

Status parse_status(const std::string& answer) {
    const auto text = name_buttons(answer);
    constexpr std::string_view connection = "Telegram: ", cache = "Cache: ", waiting = "waiting to be sent: ",
                               not_mounted = "not mounted, ", used = " used of ", read_only = ", read-only";
    Status status;
    DiskStatus* disk = nullptr;
    for (std::size_t start = 0; start < text.size();) {
        const auto end = std::min(text.find('\n', start), text.size());
        auto line = std::string_view(text).substr(start, end - start);
        start = end + 1;
        if (line.starts_with(connection)) {
            status.connection = line.substr(connection.size());
        } else if (line.starts_with("    ") && disk) {
            line.remove_prefix(4);
            if (line.find(take_over) != line.npos) disk->other_writer = true;
            if (line.starts_with(waiting)) disk->waiting = line.substr(waiting.size());
            else disk->problem += (disk->problem.empty() ? "" : "\n") + std::string(line);
        } else if (line.size() > 4 && line.substr(1, 3) == ":  ") {
            disk = &status.disks[std::string(line.substr(0, 2))];
            // A disk name has no colon.
            const auto state = line.substr(std::min(line.find(": ", 4), line.size() - 2) + 2);
            disk->mounted = !state.starts_with(not_mounted);
            if (disk->mounted) {
                disk->used = state.substr(0, state.find(used));
                disk->read_only = state.ends_with(read_only);
            } else {
                disk->problem = state.substr(not_mounted.size());
            }
        } else {
            disk = nullptr;
            if (line.starts_with(cache)) status.cache = line.substr(cache.size());
            else status.others += std::string(line) + '\n';
        }
    }
    return status;
}

Outcome run_unmounted(const Run& run, const std::vector<std::string>& arguments, const std::string& input, Remount remount) {
    const auto unmount = run({"unmount"}, "");
    if (!unmount.done) return unmount;
    auto outcome = run(arguments, input);
    const bool mounted = unmount.output.find("Disks unmounted") != std::string::npos;
    if (remount == Remount::always ? outcome.done || mounted : mounted && !(remount == Remount::unless_done && outcome.done)) {
        const auto mount = run({"mount"}, "");
        if (!mount.done) {
            outcome.done = false;
            outcome.output += mount.output;
        }
    }
    return outcome;
}

std::optional<Recovery> take_recovery(std::string& output) {
    const auto title = output.find("Recovery code of \"");
    const auto title_end = output.find(", shown only", title), code = output.find("\n\n  ", title);
    if (title == output.npos || title_end == output.npos || code == output.npos) return std::nullopt;
    const auto code_end = std::min(output.find('\n', code + 4), output.size());
    Recovery recovery{output.substr(title, title_end - title), output.substr(code + 4, code_end - code - 4)};
    // One more paragraph says what the code is for.
    const auto end = output.find("\n\n", std::min(code_end + 2, output.size()));
    output.erase(0, end == output.npos ? end : end + 2);
    return recovery;
}

}  // namespace tgdisk
