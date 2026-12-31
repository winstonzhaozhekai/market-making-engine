#ifndef MME_FILE_PATHS_H
#define MME_FILE_PATHS_H

#include <filesystem>

namespace mme {

// Check existing links as well as paths to output files that do not exist yet.
inline bool same_file(const std::filesystem::path& a, const std::filesystem::path& b) {
    if (a.empty() || b.empty()) return false;
    std::error_code ec_a, ec_b;
    if (std::filesystem::equivalent(a, b, ec_a)) return true;
    const auto ca = std::filesystem::weakly_canonical(a, ec_a);
    const auto cb = std::filesystem::weakly_canonical(b, ec_b);
    return !ec_a && !ec_b && ca == cb;
}

} // namespace mme

#endif
