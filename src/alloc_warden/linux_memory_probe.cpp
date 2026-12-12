#if defined(__linux__) || defined(__ANDROID__)

#include "alloc_warden/linux_memory_probe.hpp"

#include <algorithm>
#include <charconv>
#include <fstream>
#include <limits>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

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

std::optional<Bytes> parse_bytes(std::string_view text) {
    text = trim(text);
    if (text.empty()) {
        return std::nullopt;
    }
    Bytes value = 0;
    const auto* end = text.data() + text.size();
    const auto result = std::from_chars(text.data(), end, value);
    if (result.ec != std::errc{} || result.ptr != end) {
        return std::nullopt;
    }
    return value;
}

std::optional<std::string> read_first_line(const std::filesystem::path& path) {
    std::ifstream input(path);
    std::string line;
    if (!std::getline(input, line)) {
        return std::nullopt;
    }
    return line;
}

std::optional<Bytes> read_cgroup_inactive_file(const std::filesystem::path& dir) {
    std::ifstream input(dir / "memory.stat");
    std::string line;
    while (std::getline(input, line)) {
        const std::string_view text = trim(line);
        const auto sep = text.find_first_of(" \t");
        if (sep == std::string_view::npos) {
            continue;
        }
        if (text.substr(0, sep) == "inactive_file") {
            return parse_bytes(text.substr(sep + 1));
        }
    }
    return std::nullopt;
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

std::optional<std::vector<std::string>> read_cgroup_v2_segments(
    const std::filesystem::path& proc_root) {
    std::ifstream input(proc_root / "self/cgroup");
    std::string line;
    while (std::getline(input, line)) {
        std::string_view view(line);
        while (!view.empty() && (view.back() == '\r' || view.back() == '\n')) {
            view.remove_suffix(1);
        }
        if (!view.starts_with("0::")) {
            continue;
        }
        view.remove_prefix(3);
        if (view.empty() || view.front() != '/' || view.find('\0') != std::string_view::npos) {
            return std::nullopt;
        }
        std::vector<std::string> segments;
        std::size_t pos = 0;
        while (pos < view.size()) {
            const auto next = view.find('/', pos);
            const auto segment =
                next == std::string_view::npos ? view.substr(pos) : view.substr(pos, next - pos);
            if (!segment.empty()) {
                if (segment == "." || segment == "..") {
                    return std::nullopt;
                }
                segments.emplace_back(segment);
            }
            if (next == std::string_view::npos) {
                break;
            }
            pos = next + 1;
        }
        return segments;
    }
    return std::nullopt;
}

struct CgroupMemoryLimits {
    std::optional<Bytes> limit;
    std::optional<Bytes> available;
    bool current_missing = false;
};

std::optional<CgroupMemoryLimits> query_cgroup_v2_limits(const std::filesystem::path& proc_root,
                                                         const std::filesystem::path& cgroup_root) {
    if (cgroup_root.empty()) {
        return std::nullopt;
    }
    const auto segments = read_cgroup_v2_segments(proc_root);
    if (!segments) {
        return std::nullopt;
    }

    std::vector<std::filesystem::path> hierarchy;
    hierarchy.reserve(segments->size() + 1);
    std::filesystem::path current = cgroup_root;
    hierarchy.push_back(current);
    for (const auto& segment : *segments) {
        current /= segment;
        hierarchy.push_back(current);
    }

    std::error_code ec;
    if (!std::filesystem::is_directory(hierarchy.back(), ec) || ec) {
        // In cgroupns=host containers, /proc/self/cgroup may report a host-side path while
        // cgroup_root itself is mounted directly to the container's cgroup directory.
        if (!read_first_line(cgroup_root / "memory.max").has_value()) {
            return std::nullopt;
        }
        hierarchy.clear();
        hierarchy.push_back(cgroup_root);
    }

    CgroupMemoryLimits result;
    for (const auto& dir : hierarchy) {
        const auto max_line = read_first_line(dir / "memory.max");
        if (!max_line) {
            continue;
        }
        const std::string_view max_text = trim(*max_line);
        if (max_text.empty() || max_text == "max") {
            continue;
        }
        const auto limit = parse_bytes(max_text);
        if (!limit) {
            continue;
        }
        result.limit = result.limit ? std::min(*result.limit, *limit) : *limit;

        const auto cur_line = read_first_line(dir / "memory.current");
        const auto usage = cur_line ? parse_bytes(*cur_line) : std::nullopt;
        if (!usage) {
            result.current_missing = true;
            continue;
        }
        // Exclude reclaimable inactive file cache (consistent with cAdvisor/JVM/Go).
        // Missing or malformed memory.stat falls back conservatively to 0 reclaimable bytes.
        const Bytes inactive_file = read_cgroup_inactive_file(dir).value_or(0);
        const Bytes effective_usage = *usage > inactive_file ? *usage - inactive_file : 0;
        const Bytes headroom = *limit > effective_usage ? *limit - effective_usage : 0;
        result.available = result.available ? std::min(*result.available, headroom) : headroom;
    }

    if (!result.limit) {
        return std::nullopt;
    }
    return result;
}

}  // namespace

LinuxMemoryProbe::LinuxMemoryProbe(std::filesystem::path proc_root,
                                   std::filesystem::path cgroup_root)
    : proc_root_(std::move(proc_root)), cgroup_root_(std::move(cgroup_root)) {}

MemoryObservation LinuxMemoryProbe::sample(MemoryDetail detail) const {
    MemoryObservation observation;
    observation.detail = detail;
    // Stamp before procfs/cgroup reads so freshness checks stay conservative even under slow reads.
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

    if (const auto cgroup = query_cgroup_v2_limits(proc_root_, cgroup_root_)) {
        device.total = device.total ? std::min(*device.total, *cgroup->limit) : *cgroup->limit;
        if (cgroup->current_missing || !cgroup->available) {
            // A finite cgroup limit is active, but memory.current could not be read reliably.
            // Clear device.available so pressure controllers fail closed instead of trusting host
            // MemAvailable.
            device.available.reset();
        } else {
            device.available = device.available ? std::min(*device.available, *cgroup->available)
                                                : *cgroup->available;
            if (device.total && *device.available > *device.total) {
                device.available = *device.total;
            }
        }
    }

    return observation;
}

}  // namespace alloc_warden

#endif  // defined(__linux__) || defined(__ANDROID__)
