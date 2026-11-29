#include "gamebox_core.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <fstream>
#include <sstream>
#include <stdexcept>
#include <system_error>
#include <unistd.h>

namespace gamebox {
namespace {
std::string value(const std::map<std::string, std::string>& env, const std::string& key) {
    auto it = env.find(key);
    return it == env.end() ? "" : it->second;
}
std::string trim(std::string s) {
    auto ws = [](unsigned char c) { return std::isspace(c); };
    s.erase(s.begin(), std::find_if_not(s.begin(), s.end(), ws));
    s.erase(std::find_if_not(s.rbegin(), s.rend(), ws).base(), s.end());
    return s;
}
std::string json_escape(const std::string& s) {
    std::string out;
    for (unsigned char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default: if (c < 0x20) throw std::invalid_argument("Settings contain an unsupported control character."); else out += static_cast<char>(c);
        }
    }
    return out;
}
std::string json_string(const std::string& json, const std::string& key, const std::string& fallback) {
    const auto marker = "\"" + key + "\"";
    auto p = json.find(marker);
    if (p == std::string::npos || (p = json.find(':', p + marker.size())) == std::string::npos) return fallback;
    p = json.find('"', p + 1);
    if (p == std::string::npos) return fallback;
    std::string out;
    for (++p; p < json.size(); ++p) {
        char c = json[p];
        if (c == '"') return out;
        if (c == '\\') {
            if (++p >= json.size()) throw std::runtime_error("Invalid escape in settings JSON.");
            switch (json[p]) { case 'n': out += '\n'; break; case 'r': out += '\r'; break; case 't': out += '\t'; break; case '"': out += '"'; break; case '\\': out += '\\'; break; default: throw std::runtime_error("Unsupported escape in settings JSON."); }
        } else out += c;
    }
    throw std::runtime_error("Unterminated string in settings JSON.");
}
bool json_bool(const std::string& json, const std::string& key, bool fallback) {
    auto p = json.find("\"" + key + "\"");
    if (p == std::string::npos || (p = json.find(':', p)) == std::string::npos) return fallback;
    p = json.find_first_not_of(" \t\r\n", p + 1);
    if (p == std::string::npos) return fallback;
    if (json.compare(p, 4, "true") == 0) return true;
    if (json.compare(p, 5, "false") == 0) return false;
    return fallback;
}
int json_int(const std::string& json, const std::string& key, int fallback) {
    auto p = json.find("\"" + key + "\"");
    if (p == std::string::npos || (p = json.find(':', p)) == std::string::npos) return fallback;
    p = json.find_first_not_of(" \t\r\n", p + 1);
    if (p == std::string::npos) return fallback;
    try {
        std::size_t consumed = 0;
        const int parsed = std::stoi(json.substr(p), &consumed);
        if (consumed == 0) return fallback;
        return parsed;
    } catch (const std::exception&) {
        return fallback;
    }
}
std::vector<std::string> json_string_array(const std::string& json, const std::string& key) {
    std::vector<std::string> values;
    auto p = json.find("\"" + key + "\"");
    if (p == std::string::npos || (p = json.find('[', p)) == std::string::npos) return values;
    ++p;
    while (p < json.size()) {
        p = json.find_first_not_of(" \t\r\n,", p);
        if (p == std::string::npos || json[p] == ']') break;
        if (json[p] != '\"') throw std::runtime_error("Invalid string array in settings JSON.");
        const auto start = p++;
        bool escaped = false;
        bool terminated = false;
        for (; p < json.size(); ++p) {
            if (escaped) escaped = false;
            else if (json[p] == '\\') escaped = true;
            else if (json[p] == '\"') { ++p; terminated = true; break; }
        }
        if (!terminated) throw std::runtime_error("Unterminated string in settings JSON array.");
        values.push_back(json_string("{\"value\":" + json.substr(start, p - start) + "}", "value", {}));
    }
    return values;
}
}

std::string sdk_guess(const std::map<std::string, std::string>& env, const fs::path& home) {
    std::vector<fs::path> candidates;
    for (auto key : {"ANDROID_HOME", "ANDROID_SDK_ROOT"}) if (!value(env, key).empty()) candidates.emplace_back(value(env, key));
    candidates.emplace_back(home / ".local/share/android-gamebox/sdk");
    candidates.emplace_back(home / "Android/Sdk");
    candidates.emplace_back(home / "Android/sdk");
    for (const auto& p : candidates) if (fs::is_regular_file(p / "emulator/emulator")) return p.string();
    return (home / ".local/share/android-gamebox/sdk").string();
}
fs::path settings_file(const std::map<std::string, std::string>& env, const fs::path& home) {
    auto config = value(env, "XDG_CONFIG_HOME");
    return (config.empty() ? home / ".config" : fs::path(config)) / "android-gamebox/settings.json";
}
Settings read_settings(const fs::path& file, const Settings& defaults) {
    std::ifstream in(file);
    if (!in) return defaults;
    std::string json((std::istreambuf_iterator<char>(in)), {});
    Settings s = defaults;
    s.sdk = json_string(json, "sdk", s.sdk);
    s.avd_home = json_string(json, "avd_home", s.avd_home);
    s.image = json_string(json, "image", s.image);
    if (s.image == "system-images;android-29;google_apis_playstore;x86_64" ||
        s.image == "system-images;android-30;google_apis_playstore;x86_64") s.image = defaults.image;
    s.avd = json_string(json, "avd", s.avd);
    s.hardware_keyboard = json_bool(json, "hardware_keyboard", s.hardware_keyboard);
    s.google_sdk_license_accepted = json_bool(json, "google_sdk_license_accepted", s.google_sdk_license_accepted);
    s.display_resolution = json_int(json, "display_resolution", s.display_resolution);
    if (s.display_resolution != 720 && s.display_resolution != 1080) s.display_resolution = defaults.display_resolution;
    s.max_fps = json_int(json, "max_fps", s.max_fps);
    if (s.max_fps != 30 && s.max_fps != 60 && s.max_fps != 90) s.max_fps = defaults.max_fps;
    s.landscape = json_bool(json, "landscape", s.landscape);
    s.low_latency = json_bool(json, "low_latency", s.low_latency);
    s.quick_launch_packages = json_string_array(json, "quick_launch_packages");
    return s;
}
void write_settings(const fs::path& file, const Settings& s) {
    std::string quick_launch = "[";
    for (std::size_t i = 0; i < s.quick_launch_packages.size(); ++i) {
        if (i) quick_launch += ", ";
        quick_launch += "\"" + json_escape(s.quick_launch_packages[i]) + "\"";
    }
    quick_launch += "]";
    const std::string serialized = "{\n  \"sdk\": \"" + json_escape(s.sdk) + "\",\n  \"avd_home\": \"" + json_escape(s.avd_home)
        + "\",\n  \"image\": \"" + json_escape(s.image) + "\",\n  \"avd\": \"" + json_escape(s.avd)
        + "\",\n  \"hardware_keyboard\": " + (s.hardware_keyboard ? "true" : "false")
        + ",\n  \"google_sdk_license_accepted\": " + (s.google_sdk_license_accepted ? "true" : "false")
        + ",\n  \"display_resolution\": " + std::to_string(s.display_resolution)
        + ",\n  \"max_fps\": " + std::to_string(s.max_fps)
        + ",\n  \"landscape\": " + (s.landscape ? "true" : "false")
        + ",\n  \"low_latency\": " + (s.low_latency ? "true" : "false")
        + ",\n  \"quick_launch_packages\": " + quick_launch + "\n}\n";
    fs::create_directories(file.parent_path());
    auto tmp = file; tmp += ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) throw std::runtime_error("Cannot write settings file: " + tmp.string());
        out << serialized;
        if (!out) throw std::runtime_error("Failed while writing settings file: " + tmp.string());
    }
    std::error_code ec; fs::rename(tmp, file, ec);
    if (ec) { fs::remove(tmp); throw std::runtime_error("Cannot replace settings file: " + ec.message()); }
}
std::map<std::string, std::string> sdk_environment(const std::map<std::string, std::string>& original, const fs::path& sdk, const fs::path& avd_home) {
    auto env = original;
    env["ANDROID_HOME"] = sdk.string();
    env["ANDROID_SDK_ROOT"] = sdk.string();
    env["ANDROID_AVD_HOME"] = avd_home.string();
    const auto platform_tools = (sdk / "platform-tools").string();
    const auto current_path = value(original, "PATH");
    if (current_path == platform_tools || current_path.rfind(platform_tools + ":", 0) == 0)
        env["PATH"] = current_path;
    else
        env["PATH"] = current_path.empty() ? platform_tools : platform_tools + ":" + current_path;
    return env;
}
fs::path find_tool(const fs::path& sdk, const std::string& name, const std::vector<fs::path>& search_path) {
    const std::vector<fs::path> candidates = {sdk/"emulator"/name, sdk/"platform-tools"/name,
        sdk/"cmdline-tools/latest/bin"/name, sdk/"cmdline-tools/bin"/name, sdk/"tools/bin"/name, sdk/name};
    for (const auto& p : candidates) if (fs::is_regular_file(p)) return p;
    for (const auto& dir : search_path) { auto p = dir/name; if (fs::is_regular_file(p)) return p; }
    throw std::runtime_error("Could not find " + name + ". Set the SDK folder to your Android SDK location.");
}
fs::path find_executable(const std::string& name, const std::string& path_value) {
    if (name.empty() || name.find('/') != std::string::npos)
        throw std::invalid_argument("Executable name must be a simple file name.");
    std::size_t begin = 0;
    while (begin <= path_value.size()) {
        const auto end = path_value.find(':', begin);
        const auto component = path_value.substr(begin, end == std::string::npos ? std::string::npos : end - begin);
        const fs::path candidate = (component.empty() ? fs::path(".") : fs::path(component)) / name;
        if (fs::is_regular_file(candidate) && ::access(candidate.c_str(), X_OK) == 0)
            return candidate;
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    throw std::runtime_error("Could not find executable " + name + " on PATH. Install scrcpy to display the emulator without its side controls.");
}
fs::path avd_config(const fs::path& avd_home, const std::string& name) {
    if (name.empty() || name.find('/') != std::string::npos || name.find("..") != std::string::npos) throw std::invalid_argument("Invalid AVD name.");
    return avd_home / (name + ".avd/config.ini");
}
int avd_api_level(const fs::path& config) {
    std::ifstream in(config);
    if (!in) return 0;
    std::string line;
    int image_api = 0;
    int target_api = 0;
    while (std::getline(in, line)) {
        line = trim(line);
        const bool is_image = line.rfind("image.sysdir.", 0) == 0;
        const bool is_target = line.rfind("target=", 0) == 0;
        if (!is_image && !is_target) continue;
        const auto marker = line.find("android-");
        if (marker == std::string::npos) continue;
        const auto begin = marker + 8;
        auto end = begin;
        while (end < line.size() && std::isdigit(static_cast<unsigned char>(line[end]))) ++end;
        if (end == begin) continue;
        try {
            const int api = std::stoi(line.substr(begin, end - begin));
            if (is_image) image_api = api;
            else target_api = api;
        } catch (const std::exception&) {
            if (is_image) image_api = 0;
            else target_api = 0;
        }
    }
    return image_api != 0 ? image_api : target_api;
}
std::vector<std::string> emulator_serials(const std::string& adb_devices_output) {
    std::vector<std::string> serials;
    std::istringstream lines(adb_devices_output);
    std::string line;
    while (std::getline(lines, line)) {
        std::istringstream fields(line);
        std::string serial;
        fields >> serial;
        if (serial.rfind("emulator-", 0) == 0 &&
            std::find(serials.begin(), serials.end(), serial) == serials.end())
            serials.push_back(serial);
    }
    return serials;
}
int next_emulator_port(const std::vector<std::string>& existing_serials) {
    constexpr int first_port = 5554;
    constexpr int last_port = 5682;
    std::vector<bool> used(static_cast<std::size_t>((last_port - first_port) / 2 + 1), false);
    for (const auto& serial : existing_serials) {
        constexpr const char* prefix = "emulator-";
        if (serial.rfind(prefix, 0) != 0) continue;
        const auto suffix = serial.substr(9);
        try {
            std::size_t consumed = 0;
            const int port = std::stoi(suffix, &consumed);
            if (consumed != suffix.size() || port < first_port || port > last_port || port % 2 != 0) continue;
            used[static_cast<std::size_t>((port - first_port) / 2)] = true;
        } catch (const std::exception&) {
            continue;
        }
    }
    for (int port = first_port; port <= last_port; port += 2)
        if (!used[static_cast<std::size_t>((port - first_port) / 2)]) return port;
    throw std::runtime_error("No free Android emulator ports remain (5554–5682).");
}
bool is_android_emulator_process(const std::string& process_name, const std::string& command_line) {
    const auto has_argument = [&command_line](const std::string& wanted) {
        std::size_t begin = 0;
        while (begin < command_line.size()) {
            const auto end = command_line.find('\0', begin);
            if (command_line.substr(begin, end == std::string::npos ? std::string::npos : end - begin) == wanted) return true;
            if (end == std::string::npos) break;
            begin = end + 1;
        }
        return false;
    };
    if (process_name == "emulator") return has_argument("-avd");
    return process_name.rfind("qemu-system", 0) == 0 &&
        (has_argument("-android-hw") || has_argument("-avd") || command_line.find("hardware-qemu.ini") != std::string::npos);
}
bool kvm_acceleration_available(const std::string& diagnostic) {
    return diagnostic.find("KVM") != std::string::npos &&
           diagnostic.find("installed and usable") != std::string::npos;
}
std::optional<int> percentage_in_output(const std::string& text) {
    const auto marker = text.find('%');
    if (marker == std::string::npos || marker == 0) return std::nullopt;
    auto begin = marker;
    while (begin > 0 && std::isdigit(static_cast<unsigned char>(text[begin - 1]))) --begin;
    if (begin == marker) return std::nullopt;
    try {
        const int value = std::stoi(text.substr(begin, marker - begin));
        if (value < 0 || value > 100) return std::nullopt;
        return value;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}
void configure_avd(const fs::path& config, bool keyboard, bool landscape, int display_resolution) {
    if (!fs::exists(config)) throw std::runtime_error("AVD config does not exist: " + config.string());
    if (display_resolution != 720 && display_resolution != 1080)
        throw std::invalid_argument("Display resolution must be 720p or 1080p.");
    std::ifstream in(config); if (!in) throw std::runtime_error("Cannot read AVD config: " + config.string());
    std::vector<std::string> lines; std::string line; while (std::getline(in, line)) lines.push_back(line);
    auto set = [&](const std::string& key, const std::string& val) {
        const std::string prefix = key + "="; bool found = false;
        for (auto& l : lines) if (trim(l).rfind(prefix, 0) == 0) { l = key + "=" + val; found = true; }
        if (!found) lines.push_back(key + "=" + val);
    };
    set("hw.keyboard", keyboard ? "yes" : "no");
    // Tell the Android emulator that the device has physical navigation keys.
    // QEMU exposes this as qemu.hw.mainkeys=1, so SystemUI omits the soft navbar.
    set("hw.mainKeys", "yes");
    set("hw.initialOrientation", landscape ? "landscape" : "portrait");
    set("hw.gpu.enabled", "yes");
    set("hw.gpu.mode", "host");
    set("hw.ramSize", "4G");
    set("hw.lcd.width", std::to_string(display_resolution));
    set("hw.lcd.height", std::to_string(display_resolution * 16 / 9));
    // Keep a 720 dp short edge at both supported resolutions. Besides making
    // UI scale consistent, this gives Launcher3 a tablet-sized profile so its
    // home screen can lay out in landscape instead of letterboxing as a phone.
    set("hw.lcd.density", display_resolution == 720 ? "160" : "240");
    set("showDeviceFrame", "no");
    auto tmp = config; tmp += ".tmp"; std::ofstream out(tmp, std::ios::trunc);
    if (!out) throw std::runtime_error("Cannot update AVD config: " + tmp.string());
    for (const auto& l : lines) out << l << '\n';
    out.close();
    if (!out) { fs::remove(tmp); throw std::runtime_error("Failed while writing AVD config."); }
    std::error_code ec; fs::rename(tmp, config, ec); if (ec) { fs::remove(tmp); throw std::runtime_error("Cannot replace AVD config: " + ec.message()); }
}
void validate_image_package(const std::string& image) {
    std::vector<std::string> fields;
    std::size_t begin = 0;
    while (begin <= image.size()) {
        const auto end = image.find(';', begin);
        fields.push_back(image.substr(begin, end == std::string::npos ? std::string::npos : end - begin));
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    if (fields.size() != 4 || fields[0] != "system-images" ||
        std::any_of(fields.begin() + 1, fields.end(), [](const auto& field) { return field.empty(); }))
        throw std::invalid_argument("Enter a system image package such as system-images;android-35;google_apis_playstore;x86_64.");
}
void validate_apk(const fs::path& apk) {
    if (apk.extension() != ".apk" && apk.extension() != ".APK") throw std::invalid_argument("Choose a single .apk file. Split .apks bundles are not supported.");
    if (!fs::is_regular_file(apk)) throw std::invalid_argument("Choose an existing .apk file first.");
}
std::vector<std::string> emulator_arguments(const std::string& name, int port) {
    if (name.empty()) throw std::invalid_argument("Select an AVD first.");
    if (port < 5554 || port > 5682 || port % 2 != 0)
        throw std::invalid_argument("Android emulator console port must be an even number from 5554 to 5682.");
    return {"-avd", name, "-port", std::to_string(port), "-accel", "on", "-gpu", "host",
            "-no-window", "-no-boot-anim", "-no-snapshot-save"};
}
std::vector<std::string> scrcpy_arguments(const std::string& serial, int display_resolution,
                                          int max_fps, bool landscape, bool low_latency) {
    if (serial.empty() || serial.find_first_of(" \t\r\n") != std::string::npos)
        throw std::invalid_argument("A connected emulator serial is required to start scrcpy.");
    if (display_resolution != 720 && display_resolution != 1080)
        throw std::invalid_argument("Display resolution must be 720p or 1080p.");
    if (max_fps != 30 && max_fps != 60 && max_fps != 90)
        throw std::invalid_argument("Maximum frame rate must be 30, 60, or 90 FPS.");
    const int window_width = landscape ? 1280 : 720;
    const int window_height = landscape ? 720 : 1280;
    // The scrcpy window is at most 1280x720 (or 720x1280). Avoid encoding
    // 1080p frames that would immediately be downscaled by the host window.
    const int stream_size = display_resolution == 720 ? 1024 : 1280;
    return {"--serial", serial, "--window-width=" + std::to_string(window_width), "--window-height=" + std::to_string(window_height),
            "--max-size=" + std::to_string(stream_size), "--max-fps=" + std::to_string(max_fps), "--video-codec=h264", "--video-buffer=" + std::to_string(low_latency ? 0 : 50),
            "--mouse=uhid", "--mouse-bind=++++:++++", "--keyboard=uhid"};
}
std::string shell_display(const std::vector<std::string>& args) {
    std::string out;
    for (const auto& arg : args) { if (!out.empty()) out += ' '; out += arg; }
    return out;
}
} // namespace gamebox
