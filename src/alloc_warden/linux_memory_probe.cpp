#if defined(__linux__) || defined(__ANDROID__)

#include "alloc_warden/linux_memory_probe.hpp"

#include <charconv>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace alloc_warden {
namespace {

constexpr Bytes KiB = 1024;

std::string_view trim(std::string_view text) {
    constexpr std::string_view whitespace = " \t\r\n";
    const auto first = text.find_first_not_of(whitespace);
    if (first == std::string_view::npos) {
        return {};
    }
    return text.substr(first, text.find_last_not_of(whitespace) - first + 1);
}

std::optional<Bytes> parse_kib(std::string_view text) {
    text = trim(text);
    if (text.empty()) {
        return std::nullopt;
    }
    Bytes value = 0;
    const auto* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc{} || result.ptr == end ||
        (*result.ptr != ' ' && *result.ptr != '\t') ||
        trim({result.ptr, static_cast<std::size_t>(end - result.ptr)}) != "kB" ||
        value > std::numeric_limits<Bytes>::max() / KiB) {
        return std::nullopt;
    }
    // Linux procfs reports these fields as kB, meaning 1024 bytes.
    return value * KiB;
}

template <typename Visitor>
void read_fields(const std::filesystem::path& path, Visitor&& visit) {
    std::ifstream input(path);
    std::string line;
    while (std::getline(input, line)) {
        const std::string_view text(line);
        const auto colon = text.find(':');
        if (colon != std::string_view::npos &&
            !visit(text.substr(0, colon), text.substr(colon + 1))) {
            break;
        }
    }
}

}  // namespace

LinuxMemoryProbe::LinuxMemoryProbe(std::filesystem::path proc_root)
    : proc_root_(std::move(proc_root)) {}

MemoryObservation LinuxMemoryProbe::sample(MemoryDetail detail) const {
    MemoryObservation observation;
    observation.detail = detail;
    // Stamp before procfs reads so freshness checks stay conservative even under slow smaps reads.
    observation.sampled_at = std::chrono::steady_clock::now();
    auto& process = observation.process;
    auto& device = observation.device;

    bool saw_rss = false;
    bool saw_hwm = false;
    bool saw_swap = false;
    read_fields(proc_root_ / "self/status", [&](auto key, auto value) {
        if (key == "VmRSS") {
            process.resident = parse_kib(value);
            saw_rss = true;
        } else if (key == "VmHWM") {
            process.peak_resident = parse_kib(value);
            saw_hwm = true;
        } else if (key == "VmSwap") {
            process.swap = parse_kib(value);
            saw_swap = true;
        }
        return !(saw_rss && saw_hwm && saw_swap);
    });
    if (process.resident) {
        process.resident_source = ResidentMemorySource::ProcessStatus;
    }

    if (detail == MemoryDetail::Detailed) {
        std::optional<Bytes> detailed_resident;
        bool saw_detailed_rss = false;
        bool saw_pss = false;
        read_fields(proc_root_ / "self/smaps_rollup", [&](auto key, auto value) {
            if (key == "Rss") {
                detailed_resident = parse_kib(value);
                saw_detailed_rss = true;
            } else if (key == "Pss") {
                process.proportional = parse_kib(value);
                saw_pss = true;
            }
            return !(saw_detailed_rss && saw_pss);
        });
        if (detailed_resident) {
            process.resident = detailed_resident;
            process.resident_source = ResidentMemorySource::SmapsRollup;
        }
    }

    bool saw_total = false;
    bool saw_available = false;
    read_fields(proc_root_ / "meminfo", [&](auto key, auto value) {
        if (key == "MemTotal") {
            device.total = parse_kib(value);
            saw_total = true;
        } else if (key == "MemAvailable") {
            device.available = parse_kib(value);
            saw_available = true;
        }
        return !(saw_total && saw_available);
    });
    return observation;
}

}  // namespace alloc_warden

#endif  // defined(__linux__) || defined(__ANDROID__)
