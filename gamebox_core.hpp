#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace gamebox {
namespace fs = std::filesystem;

struct Settings {
    std::string sdk;
    std::string avd_home;
    std::string image = "system-images;android-31;google_apis_playstore;x86_64";
    std::string avd;
    bool hardware_keyboard = true;
    bool google_sdk_license_accepted = false;
    int display_resolution = 720;
    int max_fps = 60;
    bool landscape = true;
    bool low_latency = true;
    std::vector<std::string> quick_launch_packages;
};

std::string sdk_guess(const std::map<std::string, std::string>& env, const fs::path& home);
fs::path settings_file(const std::map<std::string, std::string>& env, const fs::path& home);
Settings read_settings(const fs::path& file, const Settings& defaults = {});
void write_settings(const fs::path& file, const Settings& settings);
std::map<std::string, std::string> sdk_environment(
    const std::map<std::string, std::string>& original, const fs::path& sdk, const fs::path& avd_home);
fs::path find_tool(const fs::path& sdk, const std::string& name,
                   const std::vector<fs::path>& search_path = {});
fs::path find_executable(const std::string& name, const std::string& path_value);
fs::path avd_config(const fs::path& avd_home, const std::string& name);
int avd_api_level(const fs::path& config);
std::vector<std::string> emulator_serials(const std::string& adb_devices_output);
int next_emulator_port(const std::vector<std::string>& existing_serials);
bool is_android_emulator_process(const std::string& process_name, const std::string& command_line);
bool kvm_acceleration_available(const std::string& diagnostic);
std::optional<int> percentage_in_output(const std::string& text);
void configure_avd(const fs::path& config, bool keyboard, bool landscape,
                   int display_resolution = 720);
void validate_image_package(const std::string& image);
void validate_apk(const fs::path& apk);
std::vector<std::string> emulator_arguments(const std::string& name, int port);
std::vector<std::string> scrcpy_arguments(const std::string& serial,
                                          int display_resolution = 720,
                                          int max_fps = 60,
                                          bool landscape = true,
                                          bool low_latency = true);
std::string shell_display(const std::vector<std::string>& args);

} // namespace gamebox
