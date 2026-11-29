#include "gamebox_core.hpp"
#include <cassert>
#include <cstdlib>
#include <fstream>
#include <iostream>
#include <stdexcept>

using namespace gamebox;
namespace fs = std::filesystem;

int main() {
    auto root = fs::temp_directory_path() / ("gamebox-tests-" + std::to_string(std::rand()));
    fs::create_directories(root);
    try {
        auto sdk = root / "sdk";
        fs::create_directories(sdk / "emulator");
        std::ofstream(sdk / "emulator/emulator") << "stub";
        assert(sdk_guess({{"ANDROID_HOME", sdk.string()}}, root) == sdk.string());
        assert(sdk_guess({}, root) == (root / ".local/share/android-gamebox/sdk").string());
        assert(settings_file({{"XDG_CONFIG_HOME", "/tmp/config"}}, root) == "/tmp/config/android-gamebox/settings.json");
        assert(settings_file({}, root) == root / ".config/android-gamebox/settings.json");

        assert(Settings{}.image == "system-images;android-31;google_apis_playstore;x86_64");
        Settings s; s.sdk = "/tmp/sdk\"x"; s.avd_home = "/tmp/avd\\folder\nline\t\r"; s.image = "system-images;android-35;google_apis;x86_64"; s.avd = "Gamebox"; s.hardware_keyboard = false; s.quick_launch_packages = {"com.example.one", "com.example.two"};
        auto file = root / "config/settings.json";
        write_settings(file, s);
        auto loaded = read_settings(file);
        assert(loaded.sdk == s.sdk && loaded.avd_home == s.avd_home && loaded.image == s.image && loaded.avd == s.avd && !loaded.hardware_keyboard && loaded.quick_launch_packages == s.quick_launch_packages);
        assert(read_settings(root / "missing.json").hardware_keyboard);
        Settings invalid_settings = s; invalid_settings.sdk = std::string("bad\1value", 9);
        bool control_character = false; try { write_settings(root / "bad/settings.json", invalid_settings); } catch (const std::invalid_argument&) { control_character = true; } assert(control_character);
        std::ofstream(root / "invalid.json") << "{\"sdk\":\"bad\\q\"}";
        bool invalid_escape = false; try { read_settings(root / "invalid.json"); } catch (const std::runtime_error&) { invalid_escape = true; } assert(invalid_escape);
        std::ofstream(root / "old-default.json") << "{\"image\":\"system-images;android-30;google_apis_playstore;x86_64\"}";
        assert(read_settings(root / "old-default.json").image == "system-images;android-31;google_apis_playstore;x86_64");

        auto env = sdk_environment({{"PATH", "/bin"}, {"X", "y"}}, sdk, root / "avds");
        assert(env.at("PATH") == (sdk / "platform-tools").string() + ":/bin" && env.at("X") == "y" && env.at("ANDROID_HOME") == sdk.string());
        assert(env.at("ANDROID_SDK_ROOT") == sdk.string() && env.at("ANDROID_AVD_HOME") == (root / "avds").string());
        assert(sdk_environment({{"PATH", (sdk / "platform-tools").string() + ":/bin"}}, sdk, root / "avds").at("PATH") == (sdk / "platform-tools").string() + ":/bin");
        fs::create_directories(sdk / "platform-tools"); std::ofstream(sdk / "platform-tools/adb") << "stub";
        assert(find_tool(sdk, "adb") == sdk / "platform-tools/adb");
        bool missing_tool = false; try { find_tool(sdk, "not-a-tool"); } catch (const std::runtime_error&) { missing_tool = true; } assert(missing_tool);
        fs::create_directories(root / "bin"); std::ofstream(root / "bin/tool") << "stub";
        assert(find_tool(sdk, "tool", {root / "bin"}) == root / "bin/tool");
        auto scrcpy = root / "bin/scrcpy"; std::ofstream(scrcpy) << "#!/bin/sh\nexit 0\n";
        fs::permissions(scrcpy, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::add);
        assert(find_executable("scrcpy", (root / "bin").string()) == scrcpy);
        fs::permissions(scrcpy, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::remove);
        bool non_executable = false; try { find_executable("scrcpy", (root / "bin").string()); } catch (const std::runtime_error&) { non_executable = true; } assert(non_executable);
        fs::permissions(scrcpy, fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::add);
        bool missing_executable = false; try { find_executable("not-installed", (root / "bin").string()); } catch (const std::runtime_error&) { missing_executable = true; } assert(missing_executable);
        bool unsafe_executable = false; try { find_executable("../scrcpy", (root / "bin").string()); } catch (const std::invalid_argument&) { unsafe_executable = true; } assert(unsafe_executable);

        assert(avd_config(root / "avds", "Mine") == root / "avds/Mine.avd/config.ini");
        bool bad_name = false; try { avd_config(root / "avds", "../bad"); } catch (const std::invalid_argument&) { bad_name = true; } assert(bad_name);
        auto config = root / "Mine.avd/config.ini"; fs::create_directories(config.parent_path()); std::ofstream(config) << "hw.keyboard=no\nimage.sysdir.1=system-images/android-29/google_apis/x86_64/\ntarget=android-29\nother=1\n";
        assert(avd_api_level(config) == 29 && avd_api_level(root / "missing.ini") == 0);
        configure_avd(config, true, true);
        std::ifstream cfile(config); std::string contents((std::istreambuf_iterator<char>(cfile)), {});
        assert(contents.find("hw.keyboard=yes") != std::string::npos && contents.find("hw.mainKeys=yes") != std::string::npos && contents.find("hw.initialOrientation=landscape") != std::string::npos && contents.find("hw.gpu.enabled=yes") != std::string::npos && contents.find("hw.gpu.mode=host") != std::string::npos && contents.find("hw.ramSize=4G") != std::string::npos && contents.find("hw.lcd.width=720") != std::string::npos && contents.find("hw.lcd.height=1280") != std::string::npos && contents.find("hw.lcd.density=160") != std::string::npos && contents.find("showDeviceFrame=no") != std::string::npos && contents.find("other=1") != std::string::npos);
        configure_avd(config, false, true);
        cfile = std::ifstream(config); contents.assign((std::istreambuf_iterator<char>(cfile)), {});
        assert(contents.find("hw.initialOrientation=landscape") != std::string::npos && contents.find("hw.keyboard=no") != std::string::npos && contents.find("hw.mainKeys=yes") != std::string::npos && contents.find("hw.gpu.mode=host") != std::string::npos);
        bool missing_config = false; try { configure_avd(root / "missing.ini", true, true); } catch (const std::runtime_error&) { missing_config = true; } assert(missing_config);
        std::ofstream(config, std::ios::app) << "target=android-35\n";
        assert(avd_api_level(config) == 29); // image.sysdir.1 takes precedence over the legacy target field.
        auto target_only = root / "target-only.ini"; std::ofstream(target_only) << "target=android-29\n";
        assert(avd_api_level(target_only) == 29);
        auto image_precedence = root / "image-precedence.ini"; std::ofstream(image_precedence) << "target=android-29\nimage.sysdir.1=system-images/android-35/google_apis/x86_64/\n";
        assert(avd_api_level(image_precedence) == 35);
        assert(emulator_serials("List of devices attached\nemulator-5554\tdevice product:a\n192.168.1.7:5555\tdevice\nemulator-5556\toffline\nemulator-5554\tdevice\n") == std::vector<std::string>({"emulator-5554", "emulator-5556"}));
        assert(next_emulator_port({"emulator-5554", "emulator-5556", "emulator-9999", "emulator-5555"}) == 5558);
        assert(kvm_acceleration_available("accel: 0\nKVM (version 12) is installed and usable.\n"));
        assert(!kvm_acceleration_available("accel: 8\n/dev/kvm is not found.\n"));
        std::vector<std::string> all_ports_used;
        for (int port = 5554; port <= 5682; port += 2) all_ports_used.push_back("emulator-" + std::to_string(port));
        bool no_emulator_port = false; try { next_emulator_port(all_ports_used); } catch (const std::runtime_error&) { no_emulator_port = true; } assert(no_emulator_port);
        const char emulator_process_args[] = "emulator\0-avd\0Gamebox";
        const char android_qemu_args[] = "qemu-system-x86_64\0-android-hw\0/path/hardware-qemu.ini";
        const char android_qemu_avd_args[] = "qemu-system-x86_64\0-avd\0Gamebox";
        const char generic_qemu_args[] = "qemu-system-x86_64\0-machine\0q35";
        const char scrcpy_args[] = "scrcpy\0--serial\0emulator-5554";
        assert(is_android_emulator_process("emulator", std::string(emulator_process_args, sizeof(emulator_process_args) - 1)));
        assert(is_android_emulator_process("qemu-system-x86_64", std::string(android_qemu_args, sizeof(android_qemu_args) - 1)));
        assert(is_android_emulator_process("qemu-system-x86_64", std::string(android_qemu_avd_args, sizeof(android_qemu_avd_args) - 1)));
        assert(!is_android_emulator_process("qemu-system-x86_64", std::string(generic_qemu_args, sizeof(generic_qemu_args) - 1)));
        assert(!is_android_emulator_process("scrcpy", std::string(scrcpy_args, sizeof(scrcpy_args) - 1)));
        assert(percentage_in_output("Downloading Android image: 42%") == 42);
        assert(percentage_in_output("100% complete") == 100);
        assert(!percentage_in_output("Downloading image"));
        assert(!percentage_in_output("102% complete"));

        validate_image_package("system-images;android-35;google_apis_playstore;x86_64");
        bool bad_image = false; try { validate_image_package("platform-tools"); } catch (const std::invalid_argument&) { bad_image = true; } assert(bad_image);
        bool incomplete_image = false; try { validate_image_package("system-images;android-35;;x86_64"); } catch (const std::invalid_argument&) { incomplete_image = true; } assert(incomplete_image);
        bool extra_image_field = false; try { validate_image_package("system-images;android-35;google_apis;x86_64;extra"); } catch (const std::invalid_argument&) { extra_image_field = true; } assert(extra_image_field);
        auto apk = root / "app.apk"; std::ofstream(apk) << "stub"; validate_apk(apk);
        bool bad_ext = false; try { validate_apk(root / "app.apks"); } catch (const std::invalid_argument&) { bad_ext = true; } assert(bad_ext);
        bool missing_apk = false; try { validate_apk(root / "missing.apk"); } catch (const std::invalid_argument&) { missing_apk = true; } assert(missing_apk);
        auto upper_apk = root / "APP.APK"; std::ofstream(upper_apk) << "stub"; validate_apk(upper_apk);
        auto args = emulator_arguments("Gamebox", 5556); assert(args == std::vector<std::string>({"-avd", "Gamebox", "-port", "5556", "-accel", "on", "-gpu", "host", "-no-window", "-no-boot-anim", "-no-snapshot-save"}));
        bool no_avd = false; try { emulator_arguments("", 5554); } catch (const std::invalid_argument&) { no_avd = true; } assert(no_avd);
        bool bad_port = false; try { emulator_arguments("Gamebox", 5555); } catch (const std::invalid_argument&) { bad_port = true; } assert(bad_port);
        const auto viewer_args = scrcpy_arguments("emulator-5554");
        assert(viewer_args == std::vector<std::string>({"--serial", "emulator-5554", "--window-width=1280", "--window-height=720", "--max-size=1024", "--max-fps=60", "--video-codec=h264", "--video-buffer=0", "--mouse=uhid", "--mouse-bind=++++:++++", "--keyboard=uhid"}));
        bool no_serial = false; try { scrcpy_arguments(""); } catch (const std::invalid_argument&) { no_serial = true; } assert(no_serial);
        bool malformed_serial = false; try { scrcpy_arguments("emulator-5554\n--fullscreen"); } catch (const std::invalid_argument&) { malformed_serial = true; } assert(malformed_serial);
        assert(shell_display({"adb", "-e", "install", "app.apk"}) == "adb -e install app.apk");
        assert(shell_display({}) == "");
        std::cout << "All Gamebox core tests passed.\n";
    } catch (...) { fs::remove_all(root); throw; }
    fs::remove_all(root);
}
