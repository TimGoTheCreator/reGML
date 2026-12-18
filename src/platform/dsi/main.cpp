#include "lookup.hpp"
#include "platform/dsi/gpu.hpp"
#include "play.hpp"
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dvm.h>
#include <exception>
#include <fat.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <nds.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

extern "C" const unsigned int __stacksize__ = 256 * 1024;

namespace {

bool mount_twl_sd_fallback() noexcept {
    blkInit();
    if (!blkDevInit(BlkDevice_TwlSdCard) || !blkDevIsPresent(BlkDevice_TwlSdCard)) {
        return false;
    }
    struct TwlSdDisc final : DvmDisc {
        static void destroy_fn(DvmDisc *) {}
        static bool read_fn(DvmDisc *, void *buf, sec_t sector, sec_t count) {
            return blkDevReadSectors(BlkDevice_TwlSdCard, buf, sector, count);
        }
        static bool write_fn(DvmDisc *, const void *buf, sec_t sector, sec_t count) {
            return blkDevWriteSectors(BlkDevice_TwlSdCard, buf, sector, count);
        }
        static void flush_fn(DvmDisc *) {}
    };
    static const DvmDiscIface kIface = {
        TwlSdDisc::destroy_fn,
        TwlSdDisc::read_fn,
        TwlSdDisc::write_fn,
        TwlSdDisc::flush_fn,
    };
    static TwlSdDisc raw_disc{};
    raw_disc.vt = &kIface;
    raw_disc.io_type = 0x44535754; // 'TWSD'
    raw_disc.features = FEATURE_MEDIUM_CANREAD | FEATURE_MEDIUM_CANWRITE;
    raw_disc.num_users = 1;
    raw_disc.sector_shift = 9;
    raw_disc.num_sectors = 0xFFFFFFFFu;
    DvmDisc *cached = dvmDiscCacheCreate(&raw_disc, 32, 8);
    if (!cached) {
        return false;
    }
    const unsigned mounted = dvmProbeMountDisc("sd", cached);
    if (mounted == 0) {
        dvmDiscRemoveUser(cached);
        return false;
    }
    chdir("sd:/");
    return true;
}

void wait_for_key_press() noexcept {
    std::printf("\nPress any button to exit...\n");
    std::fflush(stdout);
    scanKeys();
    swiWaitForVBlank();
    while (pmMainLoop()) {
        scanKeys();
        if (keysDown() != 0u) {
            break;
        }
        swiWaitForVBlank();
    }
}

void ensure_directory_exists(const std::filesystem::path &dir) noexcept {
    std::error_code ec;
    if (std::filesystem::is_directory(dir, ec)) {
        return;
    }
    ec.clear();
    std::filesystem::create_directories(dir, ec);
    if (std::filesystem::is_directory(dir, ec)) {
        return;
    }
    const auto parent = dir.parent_path();
    if (!parent.empty()) {
        ::mkdir(parent.string().c_str(), 0777);
    }
    if (::mkdir(dir.string().c_str(), 0777) != 0 && errno != EEXIST) {
        std::printf("Warning: failed to create %s (errno=%d)\n", dir.string().c_str(), errno);
        std::fflush(stdout);
    }
}

} // namespace

int main(int argc, char **argv) {
    defaultExceptionHandler();
    if (isDSiMode()) {
        setCpuClock(true);
    }
    consoleDemoInit();
    std::printf("reGML %.*s DSi\n", static_cast<int>(regml::version.size()), regml::version.data());
    std::printf("Mode: %s (%s)\n",
                isDSiMode() ? "DSi (TWL 16MB)" : "DS (NTR 4MB)",
                (REG_SCFG_CLK & 1) ? "134MHz" : "67MHz");
    std::fflush(stdout);
    try {
        regml::dsi_gpu_begin();
        std::printf("GPU initialized\n");
        std::fflush(stdout);

        std::printf("Mounting FAT...\n");
        std::fflush(stdout);
        if (!fatInitDefault() && !mount_twl_sd_fallback()) {
            const bool sd_init = blkDevInit(BlkDevice_TwlSdCard);
            const bool sd_pres = blkDevIsPresent(BlkDevice_TwlSdCard);
            const std::uint32_t sd_secs = blkDevGetSectorCount(BlkDevice_TwlSdCard);
            std::printf("fatInitDefault() failed\n");
            std::printf("TwlSd init=%d pres=%d secs=%lu\n",
                        sd_init ? 1 : 0, sd_pres ? 1 : 0, static_cast<unsigned long>(sd_secs));
            std::fflush(stdout);
            wait_for_key_press();
            return 1;
        }
        std::printf("FAT mounted\n");
        std::fflush(stdout);

        std::filesystem::path package = "/reGML/data.win";
        std::string start_room;
        bool package_given = false;
        for (int i = 1; i < argc; ++i) {
            if (!argv[i] || argv[i][0] == '\0') {
                continue;
            }
            if (std::strcmp(argv[i], "--start-room") == 0 && i + 1 < argc && argv[i + 1]) {
                start_room = argv[++i];
            } else if (std::strncmp(argv[i], "--start-room=", 13) == 0) {
                start_room = argv[i] + 13;
            } else if (!package_given) {
                package = argv[i];
                package_given = true;
            }
        }
        if (!package_given && std::filesystem::exists("sd:/reGML/data.win")) {
            package = "sd:/reGML/data.win";
        }

        std::printf("Package: %s\n", package.string().c_str());
        if (!start_room.empty()) {
            std::printf("Start room: %s\n", start_room.c_str());
        }
        std::fflush(stdout);

        regml::PlayOptions options;
        options.start_room = start_room;
        const std::string pkg_str = package.string();
        if (pkg_str.rfind("sd:", 0) == 0 || std::filesystem::exists("sd:/")) {
            options.save_directory = "sd:/reGML/saves";
        } else {
            options.save_directory = "/reGML/saves";
        }
        ensure_directory_exists(options.save_directory);
        options.speed_controls = true;
        const auto game_directory = package.parent_path();
        if (std::filesystem::exists(game_directory / "regml-speed.txt")) {
            std::ifstream sf(game_directory / "regml-speed.txt");
            std::string raw;
            if (sf >> raw) {
                if (!raw.empty() && (raw.back() == 'x' || raw.back() == 'X')) {
                    raw.pop_back();
                }
                const double val = std::strtod(raw.c_str(), nullptr);
                if (val >= 0.01 && val <= 1000.0) {
                    options.speed_multiplier = val;
                    std::printf("Speed: %.2fx\n", val);
                    std::fflush(stdout);
                }
            }
        }
        options.debug_overlay = std::filesystem::exists(game_directory / regml::debug_overlay_marker);
        if (std::filesystem::exists(game_directory / "regml-input.txt")) {
            options.input_script = game_directory / "regml-input.txt";
        }
        if (std::filesystem::exists(game_directory / "regml-trace.enabled")) {
            options.trace_log = game_directory / "regml-trace.log";
        }
        if (std::filesystem::exists(game_directory / "regml-profile.enabled")) {
            options.profile_log = game_directory / "regml-profile.csv";
        }

        std::printf("Starting play_game...\n");
        std::fflush(stdout);
        const auto report = regml::play_game(package, options);
        std::cout << "reGML " << regml::version << " DSi\nFrames: " << report.frames
                  << "\nVM instructions: " << report.instructions << "\nRoom: " << report.room << '\n';
        return 0;
    } catch (const std::exception &error) {
        std::printf("reGML DSi error: %s\n", error.what());
        std::fflush(stdout);
        wait_for_key_press();
        return 1;
    } catch (...) {
        std::printf("reGML DSi error: unknown exception\n");
        std::fflush(stdout);
        wait_for_key_press();
        return 1;
    }
}
