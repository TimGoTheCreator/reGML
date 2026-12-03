#include "lookup.hpp"
#include "platform/wii/host.hpp"
#include "play.hpp"
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <string>
#include <string_view>

namespace {
void wii_log(std::string_view message) {
    static bool started = false;
    auto *file = std::fopen("sd:/reGML/regml-boot.log", started ? "a" : "w");
    if (!file)
        return;
    std::fwrite(message.data(), 1, message.size(), file);
    std::fwrite("\n", 1, 1, file);
    std::fflush(file);
    std::fclose(file);
    started = true;
}

[[noreturn]] void wii_terminate_handler() noexcept {
    if (const auto ex = std::current_exception()) {
        try {
            std::rethrow_exception(ex);
        } catch (const std::exception &error) {
            char buf[256];
            std::snprintf(buf, sizeof(buf), "terminate: %s", error.what());
            wii_log(buf);
        } catch (...) {
            wii_log("terminate: unknown exception");
        }
    } else {
        wii_log("terminate: called without active exception");
    }
    regml::report_wii_memory("on terminate");
    std::abort();
}
} // namespace

int main(int argc, char **argv) {
    std::set_terminate(wii_terminate_handler);
    try {
        regml::initialize_wii_platform();
        wii_log("FAT mounted");
        const std::filesystem::path package = argc > 1 ? argv[1] : "sd:/reGML/data.win";
        wii_log("starting package: " + package.string());
        regml::PlayOptions options;
        options.save_directory = "sd:/reGML/saves";
        const auto game_directory = package.parent_path();
        options.debug_overlay = std::filesystem::exists(game_directory / regml::debug_overlay_marker);
        if (std::filesystem::exists(game_directory / "regml-input.txt"))
            options.input_script = game_directory / "regml-input.txt";
        if (std::filesystem::exists(game_directory / "regml-trace.enabled"))
            options.trace_log = game_directory / "regml-trace.log";
        if (std::filesystem::exists(game_directory / "regml-profile.enabled"))
            options.profile_log = game_directory / "regml-profile.csv";
        wii_log("entering play_game");
        const auto report = regml::play_game(package, options);
        wii_log("play_game returned");
        std::cout << "reGML " << regml::version << " Wii\nFrames: " << report.frames
                  << "\nVM instructions: " << report.instructions << "\nRoom: " << report.room << '\n';
        return 0;
    } catch (const std::exception &error) {
        regml::report_wii_memory("after runtime failure");
        char buf[256];
        std::snprintf(buf, sizeof(buf), "error: %s", error.what());
        wii_log(buf);
        std::cerr << "reGML Wii error: " << error.what() << '\n';
        return 1;
    } catch (...) {
        regml::report_wii_memory("after unknown runtime failure");
        wii_log("error: unknown exception");
        std::cerr << "reGML Wii error: unknown exception\n";
        return 1;
    }
}
