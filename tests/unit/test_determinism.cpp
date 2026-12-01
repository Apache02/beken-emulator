#include <doctest/doctest.h>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <unistd.h>

namespace fs = std::filesystem;

namespace {

std::string slurp(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Runs the shipped bootloader and application for `ms` of device time with
// nothing attached to the UARTs; writes the outputs into `dir` as N.out,
// N.err, N.hits and N.ram.
int run(const fs::path &dir, int n, unsigned ms) {
    const fs::path    firmware = fs::path(BK_PROFILES_DIR) / ".." / "firmware";
    const std::string p        = (dir / std::to_string(n)).string();
    const std::string command =
        "BKEMU_PROFILES='" + std::string(BK_PROFILES_DIR) + "' NO_COLOR=1 '" + BKEMU_EXE + "' BK7252" +
        " --load bootloader:'" + (firmware / "bootloader_v0.1.0-2-g5ae564b-dirty_crc.bin").string() + "'" +
        " --load app:'" + (firmware / "app_crc.bin").string() + "'" +
        " --uart1 none --uart2 none --log-level all=debug --stop-after-ms " + std::to_string(ms) + " --hits '" + p +
        ".hits' --dump RAM1:'" + p + ".ram' > '" + p + ".out' 2> '" + p + ".err' < /dev/null";
    return std::system(command.c_str());
}

} // namespace

TEST_CASE("two runs of the same firmware give the same output, logs, block counts and RAM") {
    const fs::path dir = fs::temp_directory_path() / ("bk7252-determinism-" + std::to_string(::getpid()));
    fs::remove_all(dir);
    fs::create_directories(dir);
    REQUIRE(run(dir, 1, 60) == 0);
    REQUIRE(run(dir, 2, 60) == 0);
    for (const char *ext : {".out", ".hits", ".ram"}) {
        const std::string a = slurp(dir / ("1" + std::string(ext)));
        CHECK_MESSAGE(!a.empty(), ext);
        CHECK_MESSAGE(a == slurp(dir / ("2" + std::string(ext))), ext);
    }
    // The logs and the stop report; the file names in the report differ.
    std::string a = slurp(dir / "1.err"), b = slurp(dir / "2.err");
    for (std::string *s : {&a, &b})
        for (size_t at; (at = s->find(dir.string())) != std::string::npos;) s->replace(at, dir.string().size() + 2, "");
    CHECK(a.find("device time reached 60.000 ms") != std::string::npos);
    CHECK(a == b);
    fs::remove_all(dir);
}
