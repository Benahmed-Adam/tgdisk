#include <catch2/catch_test_macros.hpp>
#include <filesystem>

#include "../../apps/tgdiskw/panel.hpp"

using namespace tgdisk;

TEST_CASE("the window reads the status of the daemon") {
    const auto status = parse_status(
        "Telegram: connected\n"
        "T:  Videos é: 1.5 GB used of 2.0 TB\n"
        "    waiting to be sent: 2 files (3.0 MB), 1 change\n"
        "    upload postponed: cut\n"
        "U:  Documents: 0 bytes used of 100 GB, read-only\n"
        "    another computer was the last to write to this disk: if it has finished, run \"tgdisk takeover\" here\n"
        "V:  Other: not mounted, V: is already in use on this computer\n"
        "Not on this computer yet: Music. Run \"tgdisk unmount\", then \"tgdisk login\".\n"
        "Cache: 1.0 GB of 20.0 GB\n");
    CHECK(status.connection == "connected");
    REQUIRE(status.disks.size() == 3);
    const auto& videos = status.disks.at("T:");
    CHECK(videos.mounted);
    CHECK_FALSE(videos.read_only);
    CHECK(videos.used == "1.5 GB");
    CHECK(videos.waiting == "2 files (3.0 MB), 1 change");
    CHECK(videos.problem == "upload postponed: cut");
    CHECK(status.disks.at("U:").read_only);
    CHECK(status.disks.at("U:").waiting.empty());
    CHECK(status.disks.at("U:").other_writer);
    CHECK(status.disks.at("U:").problem == "another computer was the last to write to this disk: if it has finished, choose \"Take over\"");
    CHECK_FALSE(videos.other_writer);
    CHECK(status.cache == "1.0 GB of 20.0 GB");
    CHECK_FALSE(status.disks.at("V:").mounted);
    CHECK(status.disks.at("V:").problem == "V: is already in use on this computer");
    CHECK(status.others == "Not on this computer yet: Music. Choose \"Log in\" to add it.\n");

    for (const auto* text : {"", "\n", "T:  ", "T:  x", "T:  x:", "    alone", "Telegram: "}) CHECK_NOTHROW(parse_status(text));
}

TEST_CASE("the window names its buttons instead of the commands") {
    CHECK(name_buttons("T: is already in use: choose another letter with \"tgdisk set\"") ==
          "T: is already in use: choose another letter with \"Change\"");
    CHECK(name_buttons("session revoked: run \"tgdisk login\" again\nrun \"tgdisk login\"") ==
          "session revoked: choose \"Log in\"\nchoose \"Log in\"");
    CHECK(name_buttons("damaged index: run \"tgdisk rebuild\"") == "damaged index: run \"tgdisk rebuild\"");  // no button
}

TEST_CASE("the window shows the last lines of a long text, without cutting a character") {
    CHECK(last_lines("one\ntwo\n\n", 100) == "one\ntwo");
    CHECK(last_lines("one\ntwo\nthree\n", 9) == "two\nthree");
    CHECK(last_lines("one\ntwo\nthree\n", 8) == "three");
    CHECK(last_lines("\n", 0).empty());
    const std::string movie = "видео 😀";  // 2, 1 and 4 bytes per character
    for (std::size_t limit = 0; limit <= movie.size(); ++limit) {
        const auto text = last_lines(movie, limit);
        CHECK(text.size() <= limit);
        CHECK(text.size() + 4 > limit);
        CHECK_NOTHROW(std::filesystem::path(text).wstring());  // as the window converts it
    }
}

TEST_CASE("the recovery code leaves the output that the window may show") {
    std::string output = "The passphrase of \"Café\" will be asked once\nPassphrase, at least 12 characters: The same again: \n"
                         "Recovery code of \"Café\", shown only this once:\n\n  ABCD-0123\n\nWrite it down.\n\nno network\n";
    const auto recovery = take_recovery(output);
    REQUIRE(recovery);
    CHECK(recovery->title == "Recovery code of \"Café\"");
    CHECK(recovery->code == "ABCD-0123");
    CHECK(output == "no network\n");
    CHECK_FALSE(take_recovery(output));
    CHECK(output == "no network\n");

    std::string cut = "Recovery code of \"A\", shown only this once:\n\n  ABCD";
    REQUIRE(take_recovery(cut));
    CHECK(cut.empty());
}

TEST_CASE("the window unmounts the disks for a change, and mounts them again") {
    std::vector<std::string> ran;
    bool mounted = true, change_works = true, mount_works = true;
    const Run run = [&](const std::vector<std::string>& arguments, const std::string& input) -> Outcome {
        ran.push_back(arguments.front());
        if (arguments.front() == "unmount") return {true, mounted ? "Disks unmounted.\n" : "No disk mounted.\n"};
        if (arguments.front() == "mount") return {mount_works, mount_works ? "" : "letter taken\n"};
        CHECK(input == "delete\n");
        return {change_works, change_works ? "deleted\n" : "refused\n"};
    };
    const auto change = [&](Remount remount) {
        ran.clear();
        return run_unmounted(run, {"change"}, "delete\n", remount);
    };
    using Steps = std::vector<std::string>;
    const Steps both{"unmount", "change", "mount"}, left{"unmount", "change"};

    CHECK(change(Remount::as_before).done);
    CHECK(ran == both);
    CHECK(change(Remount::unless_done).done);
    CHECK(ran == left);
    change_works = false;
    for (const auto remount : {Remount::as_before, Remount::always, Remount::unless_done}) {
        const auto outcome = change(remount);
        CHECK_FALSE(outcome.done);
        CHECK(outcome.output == "refused\n");
        CHECK(ran == both);
    }

    mounted = false;
    CHECK_FALSE(change(Remount::always).done);
    CHECK(ran == left);
    change_works = true;
    CHECK(change(Remount::as_before).done);
    CHECK(ran == left);
    mount_works = false;
    const auto outcome = change(Remount::always);
    CHECK(ran == both);
    CHECK_FALSE(outcome.done);
    CHECK(outcome.output == "deleted\nletter taken\n");

    const Run stuck = [&](const auto&, const auto&) { return Outcome{false, "no answer"}; };
    CHECK(run_unmounted(stuck, {"change"}, "", Remount::always).output == "no answer");
}
