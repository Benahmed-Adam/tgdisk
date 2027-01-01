#include "panel.hpp"

#include <algorithm>
#include <string_view>

namespace tgdisk {

Status parse_status(const std::string& text) {
    constexpr std::string_view connection = "Telegram: ", cache = "Cache: ", takeover = "run \"tgdisk takeover\" here", waiting = "waiting to be sent: ", not_mounted = "not mounted, ",
                               used = " used of ", read_only = ", read-only";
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
            auto problem = std::string(line);
            if (const auto at = problem.find(takeover); at != problem.npos) {
                disk->other_writer = true;
                problem.replace(at, takeover.size(), "choose \"Take over\"");  // its button in the window
            }
            if (line.starts_with(waiting)) disk->waiting = line.substr(waiting.size());
            else disk->problem += (disk->problem.empty() ? "" : "\n") + problem;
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
