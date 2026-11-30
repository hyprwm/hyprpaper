#include "ConfigManager.hpp"
#include <algorithm>
#include <filesystem>
#include <glob.h>
#include <random>
#include <hyprlang.hpp>
#include <hyprutils/path/Path.hpp>
#include <hyprutils/string/String.hpp>
#include <hyprutils/utils/ScopeGuard.hpp>
#include <string>
#include <array>
#include <optional>
#include <cctype>
#include "../helpers/Logger.hpp"
#include "WallpaperMatcher.hpp"

#include <magic.h>

using namespace std::string_literals;

enum class eWallpaperOrder : uint8_t {
    ORDER_DEFAULT,
    ORDER_RANDOM,
    ORDER_RANDOM_SHUFFLE,
    ORDER_ASCENDING,
    ORDER_DESCENDING,
    ORDER_NEWEST,
    ORDER_OLDEST,
};

[[nodiscard]] static bool isImage(const std::filesystem::path& path) {
    static constexpr std::array exts{".jpg", ".jpeg", ".png", ".bmp", ".webp", ".svg"};

    auto                        ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    if (std::ranges::any_of(exts, [&ext](const auto& e) { return ext == e; }))
        return true;

    magic_t magic = magic_open(MAGIC_MIME_TYPE);
    if (magic == nullptr)
        return false;

    Hyprutils::Utils::CScopeGuard guard{[&magic] { magic_close(magic); }};

    if (magic_load(magic, nullptr) != 0)
        return false;

    const auto* result = magic_file(magic, path.string().c_str());
    if (result == nullptr)
        return false;

    return std::string(result).starts_with("image/");
}

// Forward declaration for the source handler
static Hyprlang::CParseResult handleSource(const char* COMMAND, const char* VALUE);

static std::string            getMainConfigPath() {
    static const auto paths = Hyprutils::Path::findConfig("hyprpaper");

    return paths.first.value_or("");
}

CConfigManager::CConfigManager(const std::string& configPath) :
    m_config(configPath.empty() ? getMainConfigPath().c_str() : configPath.c_str(), Hyprlang::SConfigOptions{.throwAllErrors = true, .allowMissingConfig = true}) {
    m_currentConfigPath = configPath.empty() ? getMainConfigPath() : configPath;
}

bool CConfigManager::init() {
    m_config.addConfigValue("splash", Hyprlang::INT{1});
    m_config.addConfigValue("splash_offset", Hyprlang::INT{20});
    m_config.addConfigValue("splash_opacity", Hyprlang::FLOAT{0.8});
    m_config.addConfigValue("ipc", Hyprlang::INT{1});

    m_config.addSpecialCategory("wallpaper", Hyprlang::SSpecialCategoryOptions{.key = "monitor"});
    m_config.addSpecialConfigValue("wallpaper", "monitor", Hyprlang::STRING{""});
    m_config.addSpecialConfigValue("wallpaper", "path", Hyprlang::STRING{""});
    m_config.addSpecialConfigValue("wallpaper", "fit_mode", Hyprlang::STRING{"cover"});
    m_config.addSpecialConfigValue("wallpaper", "timeout", Hyprlang::INT{-1});
    m_config.addSpecialConfigValue("wallpaper", "order", Hyprlang::STRING{"default"});
    m_config.addSpecialConfigValue("wallpaper", "recursive", Hyprlang::INT{0});

    m_config.registerHandler(&handleSource, "source", Hyprlang::SHandlerOptions{});

    m_config.commence();

    auto result = m_config.parse();

    if (result.error) {
        g_logger->log(LOG_ERR, "Config has errors:\n{}", result.getError());
        return false;
    }

    g_matcher->addStates(getSettings());
    return true;
}

Hyprlang::CConfig* CConfigManager::hyprlang() {
    return &m_config;
}

const std::string& CConfigManager::getCurrentConfigPath() const {
    return m_currentConfigPath;
}

static std::expected<std::string, std::string> resolvePath(const std::string_view& sv) {
    std::error_code ec;
    const auto      CAN = std::filesystem::canonical(sv, ec);

    if (ec)
        return std::unexpected(std::format("invalid path: {}", ec.message()));

    return CAN;
}

static std::expected<std::string, std::string> getPath(const std::string_view& sv, const std::string& basePath = "") {
    if (sv.empty())
        return std::unexpected("empty path");

    std::string path{sv};

    if (sv[0] == '~') {
        static auto HOME = getenv("HOME");
        if (!HOME || HOME[0] == '\0')
            return std::unexpected("home path but no $HOME");

        path = std::string{HOME} + "/"s + std::string{sv.substr(1)};
    } else if (!std::filesystem::path(sv).is_absolute() && !basePath.empty()) {
        // Make relative paths relative to the base path's directory
        auto baseDir = std::filesystem::path(basePath).parent_path();
        path         = (baseDir / sv).string();
    }

    return resolvePath(path);
}

static std::expected<std::vector<std::string>, std::string> getFullPath(const std::string& sv, const bool recursive) {
    if (sv.empty())
        return std::unexpected("empty path");

    static constexpr const size_t maxImagesCount{1024};

    std::vector<std::string>      result;

    const auto                    resolved = getPath(sv);
    if (!resolved)
        return std::unexpected(resolved.error());

    const auto resolvedPath = resolved.value();
    if (!std::filesystem::exists(resolvedPath))
        return std::unexpected(std::format("File '{}' does not exist", resolvedPath));

    if (std::filesystem::is_directory(resolvedPath)) {
        auto processEntry = [&result](const auto& entry) {
            if (entry.is_regular_file() && isImage(entry.path()))
                result.push_back(entry.path());
        };

        if (recursive) {
            for (const auto& entry :
                 std::filesystem::recursive_directory_iterator(resolvedPath, std::filesystem::directory_options::skip_permission_denied)) {
                processEntry(entry);
                if (result.size() >= maxImagesCount)
                    break;
            }
        } else {
            for (const auto& entry : std::filesystem::directory_iterator(resolvedPath, std::filesystem::directory_options::skip_permission_denied)) {
                processEntry(entry);
                if (result.size() >= maxImagesCount)
                    break;
            }
        }
    }
    else if (isImage(resolvedPath))
        result.push_back(resolvedPath);
    else
        return std::unexpected(std::format("File '{}' is neither an image nor a directory", resolvedPath));

    return result;
}

static std::optional<eWallpaperOrder> parseOrder(std::string_view sv) {
    static constexpr std::array<std::pair<std::string_view, eWallpaperOrder>, 7> map = {{
        {"default", eWallpaperOrder::ORDER_DEFAULT},
        {"random", eWallpaperOrder::ORDER_RANDOM},
        {"random-shuffle", eWallpaperOrder::ORDER_RANDOM_SHUFFLE},
        {"ascending", eWallpaperOrder::ORDER_ASCENDING},
        {"descending", eWallpaperOrder::ORDER_DESCENDING},
        {"newest", eWallpaperOrder::ORDER_NEWEST},
        {"oldest", eWallpaperOrder::ORDER_OLDEST},
    }};

    for (const auto& [name, val] : map) {
        if (name == sv)
            return val;
    }

    return std::nullopt;
}

static bool iless(std::string_view a, std::string_view b) {
    const size_t len = std::min(a.size(), b.size());

    for (size_t i = 0; i < len; i++) {
        const auto ca = std::tolower(static_cast<unsigned char>(a[i]));
        const auto cb = std::tolower(static_cast<unsigned char>(b[i]));
        if (ca != cb)
            return ca < cb;
    }
    if (a.size() != b.size())
        return a.size() < b.size();

    return a < b;
}

static void sortByMtime(std::vector<std::string>& paths, const bool newest) {
    std::vector<std::pair<std::filesystem::file_time_type, std::string>> mtimes;
    mtimes.reserve(paths.size());

    const auto fallback = newest ? std::filesystem::file_time_type::min() : std::filesystem::file_time_type::max();

    for (auto& p : paths) {
        std::error_code ec;
        const auto      t = std::filesystem::last_write_time(p, ec);
        mtimes.emplace_back(ec ? fallback : t, std::move(p));
    }

    std::ranges::sort(mtimes, [newest](const auto& a, const auto& b) {
        if (a.first != b.first)
            return newest ? a.first > b.first : a.first < b.first;
        return iless(a.second, b.second);
    });

    paths.clear();
    for (auto& entry : mtimes)
        paths.push_back(std::move(entry.second));
}

std::vector<CConfigManager::SSetting> CConfigManager::getSettings() {
    std::vector<CConfigManager::SSetting> result;

    auto                                  keys = m_config.listKeysForSpecialCategory("wallpaper");
    result.reserve(keys.size());

    for (auto& key : keys) {
        std::string monitor, fitMode, path, order;
        int         timeout, recursive;

        try {
            monitor = std::any_cast<Hyprlang::STRING>(m_config.getSpecialConfigValue("wallpaper", "monitor", key.c_str()));
            fitMode = std::any_cast<Hyprlang::STRING>(m_config.getSpecialConfigValue("wallpaper", "fit_mode", key.c_str()));
            path    = std::any_cast<Hyprlang::STRING>(m_config.getSpecialConfigValue("wallpaper", "path", key.c_str()));
            timeout = std::any_cast<Hyprlang::INT>(m_config.getSpecialConfigValue("wallpaper", "timeout", key.c_str()));
            order     = std::any_cast<Hyprlang::STRING>(m_config.getSpecialConfigValue("wallpaper", "order", key.c_str()));
            recursive = std::any_cast<Hyprlang::INT>(m_config.getSpecialConfigValue("wallpaper", "recursive", key.c_str()));
        } catch (...) {
            g_logger->log(LOG_ERR, "Failed parsing wallpaper for key {}", key);
            continue;
        }

        const auto RESOLVE_PATH = getFullPath(path, recursive != 0);

        if (!RESOLVE_PATH) {
            g_logger->log(LOG_ERR, "Failed to resolve path {}: {}", path, RESOLVE_PATH.error());
            continue;
        }

        if (RESOLVE_PATH.value().empty()) {
            g_logger->log(LOG_ERR, "Provided path(s) '{}' does not contain a valid image", path);
            continue;
        }

        auto resolvedPaths = RESOLVE_PATH.value();

        if (resolvedPaths.size() > 1) {
            auto parsedOrder = parseOrder(order);
            if (!parsedOrder) {
                g_logger->log(LOG_WARN, "Invalid order value '{}', falling back to default", order);
                order       = "default";
                parsedOrder = eWallpaperOrder::ORDER_DEFAULT;
            }

            switch (*parsedOrder) {
                case eWallpaperOrder::ORDER_DEFAULT: break;
                case eWallpaperOrder::ORDER_ASCENDING: std::ranges::sort(resolvedPaths, iless); break;
                case eWallpaperOrder::ORDER_DESCENDING: std::ranges::sort(resolvedPaths, [](const std::string& a, const std::string& b) { return iless(b, a); }); break;
                case eWallpaperOrder::ORDER_RANDOM:
                case eWallpaperOrder::ORDER_RANDOM_SHUFFLE: {
                    std::random_device rd;
                    std::mt19937       g(rd());
                    std::shuffle(resolvedPaths.begin(), resolvedPaths.end(), g);
                    break;
                }
                case eWallpaperOrder::ORDER_NEWEST: sortByMtime(resolvedPaths, true); break;
                case eWallpaperOrder::ORDER_OLDEST: sortByMtime(resolvedPaths, false); break;
            }

            // If timeout is -1 (not defined in config), set it to 30
            if (timeout == -1) {
                timeout = 30;
            }
        }

        g_logger->log(LOG_DEBUG, "Loaded wallpaper with monitor: '{}', fitMode: '{}', paths: '{}', order: '{}', timeout: '{}'", monitor, fitMode, resolvedPaths, order, timeout);
        result.emplace_back(SSetting{.monitor = std::move(monitor), .fitMode = std::move(fitMode), .paths = std::move(resolvedPaths), .order = std::move(order), .timeout = timeout});
    }

    return result;
}

static Hyprlang::CParseResult handleSource(const char* COMMAND, const char* VALUE) {
    Hyprlang::CParseResult result;

    const auto             value = Hyprutils::String::trim(VALUE);

    if (value.empty()) {
        result.setError("source= requires a file path");
        return result;
    }

    const auto RESOLVED_PATH = getPath(value, g_config->getCurrentConfigPath());

    if (!RESOLVED_PATH) {
        result.setError(std::format("source= path error: {}", RESOLVED_PATH.error()).c_str());
        return result;
    }

    const auto& PATH = RESOLVED_PATH.value();

    g_logger->log(LOG_DEBUG, "source: including '{}'", PATH);

    // Support glob patterns
    glob_t                        globResult;
    Hyprutils::Utils::CScopeGuard scopeGuard([&globResult]() { globfree(&globResult); });

    int                           globStatus = glob(PATH.c_str(), GLOB_TILDE | GLOB_NOSORT, nullptr, &globResult);

    if (globStatus == GLOB_NOMATCH) {
        // No glob match - try as a literal path
        std::error_code ec;
        const auto      exists = std::filesystem::exists(PATH, ec);
        if (ec || !exists) {
            result.setError(std::format("source file '{}' not found", PATH).c_str());
            return result;
        }

        // Parse the single file
        g_logger->log(LOG_DEBUG, "source: parsing file '{}'", PATH);
        auto parseResult = g_config->hyprlang()->parseFile(PATH.c_str());
        if (parseResult.error)
            result.setError(std::format("error parsing '{}': {}", PATH, parseResult.getError()).c_str());
        return result;
    }

    if (globStatus != 0) {
        result.setError(std::format("glob error for pattern '{}'", PATH).c_str());
        return result;
    }

    // Process all matched files
    g_logger->log(LOG_DEBUG, "source: glob matched {} file(s)", globResult.gl_pathc);
    for (size_t i = 0; i < globResult.gl_pathc; i++) {
        const std::string matchedPath = globResult.gl_pathv[i];

        std::error_code   ec;
        const auto        isFile = std::filesystem::is_regular_file(matchedPath, ec);
        if (ec || !isFile) {
            g_logger->log(LOG_WARN, "source: skipping non-regular file '{}'", matchedPath);
            continue;
        }

        g_logger->log(LOG_DEBUG, "source: parsing file '{}'", matchedPath);
        auto parseResult = g_config->hyprlang()->parseFile(matchedPath.c_str());
        if (parseResult.error)
            g_logger->log(LOG_ERR, "error parsing '{}': {}", matchedPath, parseResult.getError());
    }

    return result;
}
