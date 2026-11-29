#include "gamebox_core.hpp"

#include <gtkmm.h>
#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <sstream>
#include <fstream>
#include <functional>
#include <mutex>
#include <thread>
#include <csignal>
#include <utility>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
volatile std::sig_atomic_t shutdown_signal = 0;
extern "C" void handle_shutdown_signal(int signal_number) { shutdown_signal = signal_number; }

namespace {

constexpr int minimum_android_api = 31;

std::string run(const std::vector<std::string>& args, const std::map<std::string,std::string>& env,
                const std::string& input = {},
                const std::function<void(const std::string&)>& on_output = {}) {
    if (args.empty()) throw std::invalid_argument("Empty command.");
    int out_pipe[2], in_pipe[2]; if (pipe(out_pipe) != 0 || pipe(in_pipe) != 0) throw std::runtime_error("Could not create process pipe.");
    pid_t pid = fork();
    if (pid < 0) { close(out_pipe[0]); close(out_pipe[1]); throw std::runtime_error("Could not start process."); }
    if (pid == 0) {
        dup2(out_pipe[1], STDOUT_FILENO); dup2(out_pipe[1], STDERR_FILENO); dup2(in_pipe[0], STDIN_FILENO);
        close(out_pipe[0]); close(out_pipe[1]); close(in_pipe[0]); close(in_pipe[1]);
        std::vector<char*> argv; for (const auto& a : args) argv.push_back(const_cast<char*>(a.c_str())); argv.push_back(nullptr);
        std::vector<std::string> envs; for (const auto& kv : env) envs.push_back(kv.first + "=" + kv.second);
        std::vector<char*> envp; for (auto& e : envs) envp.push_back(e.data()); envp.push_back(nullptr);
        execvpe(argv[0], argv.data(), envp.data()); _exit(127);
    }
    close(out_pipe[1]); close(in_pipe[0]); if(!input.empty()) { size_t sent=0; while(sent<input.size()){auto n=write(in_pipe[1],input.data()+sent,input.size()-sent);if(n<=0)break;sent+=static_cast<size_t>(n);} } close(in_pipe[1]); std::string output, pending; char buffer[4096]; ssize_t n;
    while ((n = read(out_pipe[0], buffer, sizeof(buffer))) > 0) {
        const std::string chunk(buffer, static_cast<std::size_t>(n));
        output += chunk;
        if (!on_output) continue;
        pending += chunk;
        std::size_t delimiter = 0;
        while ((delimiter = pending.find_first_of("\r\n")) != std::string::npos) {
            const auto line = pending.substr(0, delimiter);
            if (!line.empty()) on_output(line);
            pending.erase(0, delimiter + 1);
        }
        if (pending.size() > 8192) {
            on_output(pending.substr(0, 8192));
            pending.erase(0, 8192);
        }
    }
    if (on_output && !pending.empty()) on_output(pending);
    close(out_pipe[0]); int status = 0; waitpid(pid, &status, 0);
    if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) throw std::runtime_error(output.empty() ? "Command failed: " + gamebox::shell_display(args) : output);
    return output;
}

std::string trim_output(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

std::string trim_text(std::string value) {
    const auto first = value.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    const auto last = value.find_last_not_of(" \t\r\n");
    return value.substr(first, last - first + 1);
}

bool is_valid_package_id(const std::string& package) {
    std::size_t segment_start = 0;
    std::size_t segment_count = 0;
    while (segment_start < package.size()) {
        const auto segment_end = package.find('.', segment_start);
        const auto end = segment_end == std::string::npos ? package.size() : segment_end;
        if (end == segment_start || !std::isalpha(static_cast<unsigned char>(package[segment_start]))) return false;
        for (std::size_t i = segment_start + 1; i < end; ++i) {
            const auto c = static_cast<unsigned char>(package[i]);
            if (!std::isalnum(c) && c != '_') return false;
        }
        ++segment_count;
        if (segment_end == std::string::npos) break;
        segment_start = segment_end + 1;
        if (segment_start == package.size()) return false;
    }
    return segment_count >= 2;
}

pid_t spawn_in_group(const std::string& executable, const std::vector<std::string>& args,
                     const std::map<std::string, std::string>& env, pid_t process_group) {
    const pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, process_group == 0 ? 0 : process_group);
        for (const auto& item : env) setenv(item.first.c_str(), item.second.c_str(), 1);
        std::vector<char*> argv{const_cast<char*>(executable.c_str())};
        for (const auto& arg : args) argv.push_back(const_cast<char*>(arg.c_str()));
        argv.push_back(nullptr);
        execv(executable.c_str(), argv.data());
        _exit(127);
    }
    if (pid > 0) setpgid(pid, process_group == 0 ? pid : process_group);
    return pid;
}

void reap_child(pid_t child, int& status) {
    if (child <= 0) return;
    while (waitpid(child, &status, 0) < 0 && errno == EINTR) {}
}

void terminate_process_group(pid_t group) {
    if (group <= 0) return;
    kill(-group, SIGTERM);
    for (int attempt = 0; attempt < 20; ++attempt) {
        if (kill(-group, 0) != 0 && errno == ESRCH) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    kill(-group, SIGKILL);
}

bool is_android_emulator_pid(pid_t pid, const std::string& avd_name = {}) {
    std::ifstream comm_file("/proc/" + std::to_string(pid) + "/comm");
    std::string process_name;
    if (!std::getline(comm_file, process_name)) return false;
    std::ifstream command_file("/proc/" + std::to_string(pid) + "/cmdline", std::ios::binary);
    const std::string command_line((std::istreambuf_iterator<char>(command_file)), {});
    if (!gamebox::is_android_emulator_process(process_name, command_line)) return false;
    if (avd_name.empty()) return true;
    const std::string avd_arg = std::string("-avd\0", 5) + avd_name + '\0';
    const std::string avd_config_path = "/" + avd_name + ".avd/";
    return command_line.find(avd_arg) != std::string::npos ||
           command_line.find(avd_config_path) != std::string::npos;
}

std::vector<pid_t> find_android_emulator_pids(const std::string& avd_name = {}) {
    std::vector<pid_t> pids;
    std::error_code error;
    for (std::filesystem::directory_iterator it("/proc", error), end; !error && it != end; it.increment(error)) {
        const std::string item = it->path().filename().string();
        if (item.empty() || !std::all_of(item.begin(), item.end(), [](unsigned char c) { return std::isdigit(c); })) continue;
        try {
            const pid_t pid = static_cast<pid_t>(std::stol(item));
            if (pid != getpid() && is_android_emulator_pid(pid, avd_name)) pids.push_back(pid);
        } catch (const std::exception&) {}
    }
    return pids;
}

void terminate_android_emulator_processes(const std::string& avd_name = {}) {
    const auto pids = find_android_emulator_pids(avd_name);
    for (pid_t pid : pids) kill(pid, SIGTERM);
    for (int attempt = 0; attempt < 20; ++attempt) {
        const bool still_running = std::any_of(pids.begin(), pids.end(), [&avd_name](pid_t pid) {
            return is_android_emulator_pid(pid, avd_name);
        });
        if (!still_running) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    for (pid_t pid : pids) if (is_android_emulator_pid(pid, avd_name)) kill(pid, SIGKILL);
    for (int attempt = 0; attempt < 20; ++attempt) {
        const bool still_running = std::any_of(pids.begin(), pids.end(), [&avd_name](pid_t pid) {
            return is_android_emulator_pid(pid, avd_name);
        });
        if (!still_running) return;
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
}

bool child_has_exited(pid_t child) {
    siginfo_t info{};
    if (waitid(P_PID, static_cast<id_t>(child), &info, WEXITED | WNOHANG | WNOWAIT) != 0)
        return false;
    return info.si_pid == child;
}

std::vector<int> version_parts(const std::string& version) {
    std::vector<int> parts;
    std::size_t begin = 0;
    while (begin < version.size()) {
        const auto end = version.find('.', begin);
        parts.push_back(std::stoi(version.substr(begin, end == std::string::npos ? std::string::npos : end - begin)));
        if (end == std::string::npos) break;
        begin = end + 1;
    }
    return parts;
}

std::string latest_build_tools_package(const std::string& listing) {
    std::string latest;
    std::vector<int> latest_parts;
    std::istringstream lines(listing);
    std::string line;
    while (std::getline(lines, line)) {
        const auto marker = line.find("build-tools;");
        if (marker == std::string::npos) continue;
        const auto begin = marker + std::string("build-tools;").size();
        auto end = begin;
        while (end < line.size() && (std::isdigit(static_cast<unsigned char>(line[end])) || line[end] == '.')) ++end;
        if (end == begin || line[end - 1] == '.') continue;
        const auto version = line.substr(begin, end - begin);
        const auto parts = version_parts(version);
        if (latest.empty() || std::lexicographical_compare(latest_parts.begin(), latest_parts.end(), parts.begin(), parts.end())) {
            latest = version;
            latest_parts = parts;
        }
    }
    if (latest.empty()) throw std::runtime_error("Android SDK Manager did not list any Android Build Tools packages.");
    return "build-tools;" + latest;
}

bool has_build_tools(const std::filesystem::path& sdk) {
    const auto root = sdk / "build-tools";
    std::error_code error;
    for (std::filesystem::directory_iterator it(root, error), end; !error && it != end; it.increment(error))
        if (std::filesystem::is_regular_file(it->path() / "aapt")) return true;
    return false;
}

std::filesystem::path latest_aapt(const std::filesystem::path& sdk) {
    std::filesystem::path result;
    std::vector<int> newest;
    std::error_code error;
    const auto root = sdk / "build-tools";
    for (std::filesystem::directory_iterator it(root, error), end; !error && it != end; it.increment(error)) {
        const auto executable = it->path() / "aapt";
        if (!std::filesystem::is_regular_file(executable) || ::access(executable.c_str(), X_OK) != 0) continue;
        std::vector<int> version;
        try { version = version_parts(it->path().filename().string()); }
        catch (const std::exception&) { continue; }
        if (result.empty() || std::lexicographical_compare(newest.begin(), newest.end(), version.begin(), version.end())) {
            result = executable;
            newest = std::move(version);
        }
    }
    if (result.empty()) throw std::runtime_error("Could not find an executable aapt under " + root.string() + " after installing Android Build Tools.");
    return result;
}

bool executable_file(const std::filesystem::path& path) {
    return std::filesystem::is_regular_file(path) && ::access(path.c_str(), X_OK) == 0;
}

bool sdk_tool_available(const std::filesystem::path& sdk, const std::string& name) {
    try { return executable_file(gamebox::find_tool(sdk, name)); }
    catch (const std::exception&) { return false; }
}

bool sdk_tools_installed(const std::filesystem::path& sdk) {
    if (!sdk_tool_available(sdk, "sdkmanager") ||
        !sdk_tool_available(sdk, "emulator") ||
        !sdk_tool_available(sdk, "adb")) return false;
    try { latest_aapt(sdk); return true; }
    catch (const std::exception&) { return false; }
}

std::string package_name_from_badging(const std::string& output) {
    const std::string marker = "package: name='";
    const auto begin = output.find(marker);
    if (begin == std::string::npos) throw std::runtime_error("Android aapt did not find an application package ID in the APK.");
    const auto value_begin = begin + marker.size();
    const auto end = output.find('\'', value_begin);
    if (end == std::string::npos || end == value_begin) throw std::runtime_error("Android aapt returned an invalid application package ID.");
    return output.substr(value_begin, end - value_begin);
}

int image_api_level(const std::string& package) {
    const auto marker = package.find("android-");
    if (marker == std::string::npos) return 0;
    const auto begin = marker + 8;
    auto end = begin;
    while (end < package.size() && std::isdigit(static_cast<unsigned char>(package[end]))) ++end;
    if (end == begin) return 0;
    try { return std::stoi(package.substr(begin, end - begin)); }
    catch (const std::exception&) { return 0; }
}

class GameboxWindow : public Gtk::Window {
public:
    explicit GameboxWindow(Glib::RefPtr<Gtk::Application> application) : app_ref(std::move(application)) {
        set_title("Android Gamebox"); set_default_size(940, 740); set_size_request(760, 620);
        auto home = Glib::get_home_dir(); auto env = read_env();
        auto defaults = gamebox::Settings{};
        defaults.sdk = gamebox::sdk_guess(env, home);
        defaults.avd_home = env.count("ANDROID_AVD_HOME") ? env.at("ANDROID_AVD_HOME") : (home + "/.android/avd");
        settings_path = gamebox::settings_file(env, home); settings = gamebox::read_settings(settings_path, defaults);
        set_border_width(12);
        root.set_spacing(9); add(root);
        header_row.set_spacing(8);
        root.pack_start(header_row, Gtk::PACK_SHRINK);
        title.set_markup("<big><b>Android Gamebox</b></big>\nLaunch Android apps and manage your virtual device.");
        title.set_xalign(0.0f);
        header_row.pack_start(title, Gtk::PACK_EXPAND_WIDGET);
        auto* settings_button = Gtk::manage(new Gtk::Button("Settings…"));
        header_row.pack_end(*settings_button, Gtk::PACK_SHRINK);
        settings_button->signal_clicked().connect([this]{show_settings();});
        notebook.set_scrollable(true);
        notebook.set_vexpand(true);
        root.pack_start(notebook, Gtk::PACK_EXPAND_WIDGET);
        apps_page.set_border_width(10); apps_page.set_spacing(10);
        setup_page.set_border_width(10); setup_page.set_spacing(10);
        activity_page.set_border_width(10); activity_page.set_spacing(8);
        notebook.append_page(apps_page, "Apps");
        notebook.append_page(setup_page, "Device setup");
        notebook.append_page(activity_page, "Activity");

        auto* avdbox = Gtk::manage(new Gtk::Frame("Virtual device")); apps_page.pack_start(*avdbox, Gtk::PACK_SHRINK);
        avdbox->set_border_width(10); avdbox->add(avdcol); avdcol.set_spacing(8);
        avd_label.set_text("Android device:");
        avdrow.set_spacing(7); avdcol.pack_start(avdrow, Gtk::PACK_SHRINK); avdrow.pack_start(avd_label,Gtk::PACK_SHRINK); avd_combo.set_hexpand(true); avdrow.pack_start(avd_combo);
        auto* start = Gtk::manage(new Gtk::Button("Start device")); avdrow.pack_start(*start,Gtk::PACK_SHRINK); start->signal_clicked().connect([this]{start_device();});
        stop_button.set_label("Stop"); stop_button.set_sensitive(false); avdrow.pack_start(stop_button,Gtk::PACK_SHRINK); stop_button.signal_clicked().connect([this]{stop_device();});
        auto* refresh = Gtk::manage(new Gtk::Button("Refresh")); avdrow.pack_start(*refresh,Gtk::PACK_SHRINK); refresh->signal_clicked().connect([this]{refresh_devices();});
        auto* quickbox = Gtk::manage(new Gtk::Frame("Quick Launch")); apps_page.pack_start(*quickbox, Gtk::PACK_EXPAND_WIDGET);
        quickbox->set_border_width(10); quickbox->add(quick_launch_col); quick_launch_col.set_spacing(7);
        quick_launch_hint.set_text("Add an installed Android app by package ID. Launch starts the selected device if needed.");
        quick_launch_hint.set_xalign(0.0f); quick_launch_hint.set_line_wrap(true);
        quick_launch_col.pack_start(quick_launch_hint, Gtk::PACK_SHRINK);
        quick_launch_entry.set_hexpand(true);
        quick_launch_entry.set_placeholder_text("Android package ID, e.g. com.mojang.mcpe");
        quick_launch_row.set_spacing(6);
        quick_launch_col.pack_start(quick_launch_row, Gtk::PACK_SHRINK);
        quick_launch_row.pack_start(quick_launch_entry, Gtk::PACK_EXPAND_WIDGET);
        auto* add_quick_launch = Gtk::manage(new Gtk::Button("Add app"));
        quick_launch_row.pack_start(*add_quick_launch, Gtk::PACK_SHRINK);
        add_quick_launch->signal_clicked().connect([this]{add_quick_launch_package();});
        quick_launch_entry.signal_activate().connect([this]{add_quick_launch_package();});
        quick_launch_col.pack_start(quick_launch_scroll, Gtk::PACK_EXPAND_WIDGET);
        quick_launch_scroll.set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
        quick_launch_scroll.set_min_content_height(90);
        quick_launch_scroll.set_max_content_height(220);
        quick_launch_scroll.add(quick_launch_list);
        quick_launch_list.set_spacing(5);
        refresh_quick_launch();

        auto* apkbox = Gtk::manage(new Gtk::Frame("Install an APK")); apps_page.pack_start(*apkbox,Gtk::PACK_SHRINK); apkbox->set_border_width(10); apkbox->add(apkrow); apkrow.set_spacing(7);
        apk_hint.set_text("Choose a single APK file to install it and add its package to Quick Launch.");
        apk_hint.set_xalign(0.0f); apk_hint.set_line_wrap(true); apkrow.pack_start(apk_hint, Gtk::PACK_SHRINK);
        auto* apk_controls = Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL, 7)); apkrow.pack_start(*apk_controls, Gtk::PACK_SHRINK);
        apk_entry.set_hexpand(true); apk_controls->pack_start(apk_entry, Gtk::PACK_EXPAND_WIDGET); auto* choose = Gtk::manage(new Gtk::Button("Choose APK…")); apk_controls->pack_start(*choose,Gtk::PACK_SHRINK); choose->signal_clicked().connect([this]{choose_apk();});
        auto* install = Gtk::manage(new Gtk::Button("Install & launch")); apk_controls->pack_start(*install,Gtk::PACK_SHRINK); install->signal_clicked().connect([this]{install_apk();});

        auto* sdkbox = Gtk::manage(new Gtk::Frame("Android SDK tools")); setup_page.pack_start(*sdkbox, Gtk::PACK_SHRINK);
        sdkbox->set_border_width(10); sdkbox->add(sdkcol); sdkcol.set_spacing(7); sdkcol.pack_start(sdkrow,Gtk::PACK_SHRINK);
        sdk_entry.set_text(settings.sdk); sdk_entry.set_hexpand(true); sdkrow.pack_start(sdk_entry);
        auto* browse = Gtk::manage(new Gtk::Button("Browse…")); sdkrow.pack_start(*browse, Gtk::PACK_SHRINK); browse->signal_clicked().connect([this]{choose_directory(sdk_entry,"Select Android SDK folder");});
        sdk_status_label.set_xalign(0.0f); sdk_status_label.set_line_wrap(true); sdkcol.pack_start(sdk_status_label, Gtk::PACK_SHRINK);
        sdk_install_row.set_spacing(7); sdkcol.pack_start(sdk_install_row,Gtk::PACK_SHRINK);
        sdk_install_button.set_label("Install SDK tools"); sdk_install_row.pack_start(sdk_install_button,Gtk::PACK_SHRINK); sdk_install_button.signal_clicked().connect([this]{install_sdk();});
        accept_license.set_label("I have read and accept Google's Android SDK license");
        accept_license.set_active(settings.google_sdk_license_accepted);
        sdk_license_row.set_spacing(7); sdkcol.pack_start(sdk_license_row, Gtk::PACK_SHRINK);
        sdk_license_row.pack_start(accept_license, Gtk::PACK_SHRINK);
        auto* license = Gtk::manage(new Gtk::LinkButton("https://developer.android.com/studio/terms","Read license")); sdk_license_row.pack_start(*license,Gtk::PACK_SHRINK);
        accept_license.signal_toggled().connect([this] {
            settings.google_sdk_license_accepted = accept_license.get_active();
            save();
        });
        sdk_entry.signal_changed().connect([this]{refresh_sdk_status();});

        auto* avd_home_box = Gtk::manage(new Gtk::Frame("Virtual device storage")); setup_page.pack_start(*avd_home_box, Gtk::PACK_SHRINK);
        avd_home_box->set_border_width(10); avd_home_box->add(home_row); home_row.set_spacing(7);
        home_row.pack_start(home_label,Gtk::PACK_SHRINK); avd_entry.set_text(settings.avd_home); avd_entry.set_hexpand(true); home_row.pack_start(avd_entry);
        auto* browse_home = Gtk::manage(new Gtk::Button("Browse…")); home_row.pack_start(*browse_home,Gtk::PACK_SHRINK); browse_home->signal_clicked().connect([this]{choose_directory(avd_entry,"Select Android AVD folder");});

        auto* createbox = Gtk::manage(new Gtk::Frame("System image and device")); setup_page.pack_start(*createbox,Gtk::PACK_SHRINK); createbox->set_border_width(10); createbox->add(createcol); createcol.set_spacing(7);
        createcol.pack_start(image_label,Gtk::PACK_SHRINK); image_entry.set_text(settings.image); image_entry.set_hexpand(true); createcol.pack_start(image_entry,Gtk::PACK_SHRINK);
        create_row.set_spacing(7); createcol.pack_start(create_row,Gtk::PACK_SHRINK); auto* image_btn=Gtk::manage(new Gtk::Button("Install image")); create_row.pack_start(*image_btn,Gtk::PACK_SHRINK); image_btn->signal_clicked().connect([this]{install_image();});
        auto* create_btn=Gtk::manage(new Gtk::Button("Create AVD")); create_row.pack_start(*create_btn,Gtk::PACK_SHRINK); create_btn->signal_clicked().connect([this]{create_avd();});
        createcol.pack_start(license_note,Gtk::PACK_SHRINK);
        license_note.set_text("System image downloads can take several GB. Accept the SDK license above before installing.");
        license_note.set_xalign(0.0f); license_note.set_line_wrap(true);
        image_progress.set_show_text(true);
        image_progress.set_text("Ready to install system image");
        createcol.pack_start(image_progress, Gtk::PACK_SHRINK);

        activity.set_editable(false); activity.set_wrap_mode(Gtk::WRAP_WORD_CHAR);
        activity_scroll.set_policy(Gtk::POLICY_AUTOMATIC, Gtk::POLICY_AUTOMATIC);
        activity_scroll.add(activity); activity_page.pack_start(activity_scroll, Gtk::PACK_EXPAND_WIDGET);
        auto* clear_activity = Gtk::manage(new Gtk::Button("Clear activity")); activity_actions.set_spacing(7);
        activity_actions.pack_end(*clear_activity, Gtk::PACK_SHRINK); activity_page.pack_start(activity_actions, Gtk::PACK_SHRINK);
        clear_activity->signal_clicked().connect([this]{activity.get_buffer()->set_text("");});

        bottom.set_spacing(8); root.pack_start(bottom,Gtk::PACK_SHRINK); status.set_text("Choose an app or set up an Android device."); status.set_hexpand(true); bottom.pack_start(status);
        auto* guide=Gtk::manage(new Gtk::LinkButton("https://developer.android.com/tools","Android setup guide")); bottom.pack_start(*guide,Gtk::PACK_SHRINK);
        signal_delete_event().connect([this](GdkEventAny*){save();return false;});
        signal_poll = Glib::signal_timeout().connect([this] {
            if (shutdown_signal == 0) return true;
            shutdown_signal = 0;
            stop_all_running_avds();
            app_ref->quit();
            return false;
        }, 100);
        refresh_sdk_status();
        show_all_children();
        if (sdk_tools_installed(std::filesystem::path(std::string(sdk_entry.get_text())))) {
            refresh_devices(settings.avd);
        } else {
            notebook.set_current_page(1);
            notify("Set up Android SDK tools here to get started.");
        }
    }
    ~GameboxWindow() override {
        signal_poll.disconnect();
        image_progress_pulse.disconnect();
        save();
        stopping = true;
        if (!active_serial.empty()) {
            try {
                const std::string sdk = sdk_entry.get_text(), home = avd_entry.get_text();
                const auto environment = gamebox::sdk_environment(read_env(), sdk, home);
                const auto adb = gamebox::find_tool(sdk, "adb").string();
                run({adb, "-s", active_serial, "emu", "kill"}, environment);
            } catch (const std::exception&) {}
        }
        const pid_t group = process_group.exchange(0);
        terminate_process_group(group);
        terminate_android_emulator_processes(active_avd_name);
        if (supervisor.joinable()) supervisor.join();
    }
private:
    Gtk::Box root{Gtk::ORIENTATION_VERTICAL}, header_row{Gtk::ORIENTATION_HORIZONTAL}, apps_page{Gtk::ORIENTATION_VERTICAL}, setup_page{Gtk::ORIENTATION_VERTICAL}, activity_page{Gtk::ORIENTATION_VERTICAL}, sdkcol{Gtk::ORIENTATION_VERTICAL}, sdkrow{Gtk::ORIENTATION_HORIZONTAL}, sdk_install_row{Gtk::ORIENTATION_HORIZONTAL}, sdk_license_row{Gtk::ORIENTATION_HORIZONTAL}, avdcol{Gtk::ORIENTATION_VERTICAL}, avdrow{Gtk::ORIENTATION_HORIZONTAL}, home_row{Gtk::ORIENTATION_HORIZONTAL}, apkrow{Gtk::ORIENTATION_VERTICAL}, quick_launch_col{Gtk::ORIENTATION_VERTICAL}, quick_launch_row{Gtk::ORIENTATION_HORIZONTAL}, quick_launch_list{Gtk::ORIENTATION_VERTICAL}, createcol{Gtk::ORIENTATION_VERTICAL}, create_row{Gtk::ORIENTATION_HORIZONTAL}, activity_actions{Gtk::ORIENTATION_HORIZONTAL}, bottom{Gtk::ORIENTATION_HORIZONTAL};
    Gtk::Label title, avd_label{"Available AVD:"}, home_label{"AVD folder:"}, image_label{"Android 12+ system image (Google Play x86_64):"}, license_note{"System image downloads can take several GB."}, quick_launch_hint, apk_hint, sdk_status_label, status;
    Gtk::Entry sdk_entry, avd_entry, apk_entry, image_entry, quick_launch_entry;
    Gtk::Notebook notebook; Gtk::ComboBoxText avd_combo; Gtk::CheckButton accept_license; Gtk::Button stop_button, sdk_install_button; Gtk::TextView activity; Gtk::ProgressBar image_progress; Gtk::ScrolledWindow quick_launch_scroll, activity_scroll;
    Glib::RefPtr<Gtk::Application> app_ref;
    sigc::connection signal_poll;
    Glib::Dispatcher dispatcher; std::mutex mutex; std::vector<std::string> pending_logs; std::string pending_status;
    gamebox::Settings settings; std::filesystem::path settings_path; pid_t emulator_pid = -1;
    std::string active_serial;
    std::string active_avd_name;
    std::atomic<pid_t> process_group{0};
    std::atomic_bool stopping{false};
    std::atomic_bool device_ready{false};
    std::atomic_bool image_progress_has_percent{false};
    std::mutex quick_launch_mutex;
    std::vector<std::string> queued_quick_launch_packages;
    std::optional<std::string> launch_after_stop;
    bool image_progress_active = false;
    sigc::connection image_progress_pulse;
    std::thread supervisor;

    static std::map<std::string,std::string> read_env(){std::map<std::string,std::string> m;for(char** p=environ;p&&*p;++p){std::string s=*p;auto i=s.find('=');if(i!=std::string::npos)m[s.substr(0,i)]=s.substr(i+1);}return m;}
    auto env() const {return gamebox::sdk_environment(read_env(),std::string(sdk_entry.get_text()),std::string(avd_entry.get_text()));}
    void save(){settings.sdk=sdk_entry.get_text();settings.avd_home=avd_entry.get_text();settings.image=image_entry.get_text();settings.avd=avd_combo.get_active_text();settings.google_sdk_license_accepted=accept_license.get_active();try{gamebox::write_settings(settings_path,settings);}catch(...) {}}
    void refresh_sdk_status() {
        const std::filesystem::path sdk(trim_text(sdk_entry.get_text()));
        if (sdk.empty()) {
            sdk_status_label.set_text("Choose the folder where Android SDK tools are installed.");
            sdk_install_button.set_label("Install SDK tools");
            sdk_install_button.set_sensitive(false);
            return;
        }
        if (sdk_tools_installed(sdk)) {
            sdk_status_label.set_text("Ready: command-line tools, emulator, platform-tools, and Build Tools are installed.");
            sdk_install_button.set_label("SDK tools installed");
            sdk_install_button.set_sensitive(false);
        } else {
            sdk_status_label.set_text("Some Android SDK tools are missing. Install the missing parts here.");
            sdk_install_button.set_label("Install missing SDK tools");
            sdk_install_button.set_sensitive(true);
        }
    }
    void show_settings() {
        Gtk::Dialog dialog("Settings", *this, true);
        dialog.set_default_size(470, 350);
        Gtk::Box* content = dialog.get_content_area();
        content->set_spacing(8);
        content->set_border_width(12);

        auto* hint = Gtk::manage(new Gtk::Label("Settings apply the next time Android starts."));
        hint->set_xalign(0.0f);
        content->pack_start(*hint, Gtk::PACK_SHRINK);

        Gtk::Grid grid;
        grid.set_row_spacing(9);
        grid.set_column_spacing(12);
        Gtk::ComboBoxText resolution;
        resolution.append("720p (1280 × 720)");
        resolution.append("1080p (1920 × 1080)");
        resolution.set_active(settings.display_resolution == 1080 ? 1 : 0);
        Gtk::ComboBoxText frame_rate;
        frame_rate.append("30 FPS");
        frame_rate.append("60 FPS");
        frame_rate.append("90 FPS");
        frame_rate.set_active(settings.max_fps == 30 ? 0 : settings.max_fps == 90 ? 2 : 1);
        Gtk::ComboBoxText orientation;
        orientation.append("Landscape");
        orientation.append("Portrait");
        orientation.set_active(settings.landscape ? 0 : 1);

        auto add_row = [&grid](const std::string& label_text, Gtk::Widget& control, int row) {
            auto* label = Gtk::manage(new Gtk::Label(label_text));
            label->set_xalign(0.0f);
            grid.attach(*label, 0, row, 1, 1);
            grid.attach(control, 1, row, 1, 1);
            control.set_hexpand(true);
        };
        add_row("Display resolution", resolution, 0);
        add_row("Frame rate limit", frame_rate, 1);
        add_row("Orientation", orientation, 2);

        Gtk::CheckButton keyboard;
        keyboard.set_label("Enable physical keyboard in Android");
        keyboard.set_active(settings.hardware_keyboard);
        Gtk::CheckButton low_latency;
        low_latency.set_label("Low latency video (smaller buffer)");
        low_latency.set_active(settings.low_latency);
        grid.attach(keyboard, 0, 3, 2, 1);
        grid.attach(low_latency, 0, 4, 2, 1);
        content->pack_start(grid, Gtk::PACK_SHRINK);

        auto* performance_hint = Gtk::manage(new Gtk::Label(
            "1080p uses more emulator GPU. Android stays at 1080p, while the mirror "
            "is capped at 1280px to reduce load. Try 30 FPS or 720p if gameplay feels slow."));
        performance_hint->set_xalign(0.0f);
        performance_hint->set_line_wrap(true);
        performance_hint->set_max_width_chars(72);
        content->pack_start(*performance_hint, Gtk::PACK_SHRINK);

        dialog.add_button("Cancel", Gtk::RESPONSE_CANCEL);
        dialog.add_button("Save settings", Gtk::RESPONSE_OK);
        dialog.set_default_response(Gtk::RESPONSE_OK);
        dialog.show_all();
        if (dialog.run() != Gtk::RESPONSE_OK) return;

        settings.display_resolution = resolution.get_active_row_number() == 1 ? 1080 : 720;
        const int fps_row = frame_rate.get_active_row_number();
        settings.max_fps = fps_row == 0 ? 30 : fps_row == 2 ? 90 : 60;
        settings.landscape = orientation.get_active_row_number() != 1;
        settings.hardware_keyboard = keyboard.get_active();
        settings.low_latency = low_latency.get_active();
        save();
        notify(emulator_pid > 0
            ? "Settings saved. Restart the device to apply them."
            : "Settings saved.");
    }
    bool validate_quick_launch_package(const std::string& package, std::optional<std::size_t> editing = std::nullopt) {
        if (!is_valid_package_id(package)) {
            notify("Enter a package ID with at least two dot-separated parts, such as com.mojang.mcpe.");
            return false;
        }
        for (std::size_t i = 0; i < settings.quick_launch_packages.size(); ++i) {
            if (i != editing && settings.quick_launch_packages[i] == package) {
                notify("That package ID is already in Quick Launch.");
                return false;
            }
        }
        return true;
    }
    void add_quick_launch_package() {
        const std::string package = trim_text(quick_launch_entry.get_text());
        if (!validate_quick_launch_package(package)) return;
        settings.quick_launch_packages.push_back(package);
        save();
        quick_launch_entry.set_text("");
        refresh_quick_launch();
        notify("Added " + package + " to Quick Launch.");
    }
    void edit_quick_launch_package(std::size_t index) {
        if (index >= settings.quick_launch_packages.size()) return;
        Gtk::Dialog dialog("Edit Quick Launch app", *this, true);
        Gtk::Box* content = dialog.get_content_area();
        content->set_spacing(6);
        auto* prompt = Gtk::manage(new Gtk::Label("Android package ID (for example, com.mojang.mcpe):"));
        prompt->set_xalign(0.0f);
        Gtk::Entry entry;
        entry.set_text(settings.quick_launch_packages[index]);
        entry.set_hexpand(true);
        content->pack_start(*prompt, Gtk::PACK_SHRINK);
        content->pack_start(entry, Gtk::PACK_SHRINK);
        dialog.add_button("Cancel", Gtk::RESPONSE_CANCEL);
        dialog.add_button("Save", Gtk::RESPONSE_OK);
        dialog.set_default_response(Gtk::RESPONSE_OK);
        dialog.show_all();
        if (dialog.run() != Gtk::RESPONSE_OK || index >= settings.quick_launch_packages.size()) return;
        const std::string package = trim_text(entry.get_text());
        if (!validate_quick_launch_package(package, index)) return;
        settings.quick_launch_packages[index] = package;
        save();
        refresh_quick_launch();
        notify("Updated Quick Launch package ID.");
    }
    void delete_quick_launch_package(std::size_t index) {
        if (index >= settings.quick_launch_packages.size()) return;
        const std::string package = settings.quick_launch_packages[index];
        settings.quick_launch_packages.erase(settings.quick_launch_packages.begin() + static_cast<std::ptrdiff_t>(index));
        save();
        refresh_quick_launch();
        notify("Removed " + package + " from Quick Launch.");
    }
    void refresh_quick_launch(){
        for(auto* child:quick_launch_list.get_children()) quick_launch_list.remove(*child);
        for(std::size_t i = 0; i < settings.quick_launch_packages.size(); ++i){
            const auto package = settings.quick_launch_packages[i];
            auto* row=Gtk::manage(new Gtk::Box(Gtk::ORIENTATION_HORIZONTAL,6));
            auto* label=Gtk::manage(new Gtk::Label(package)); label->set_xalign(0.0f); label->set_hexpand(true); row->pack_start(*label,Gtk::PACK_EXPAND_WIDGET);
            auto* launch=Gtk::manage(new Gtk::Button("Launch")); row->pack_start(*launch,Gtk::PACK_SHRINK);
            launch->signal_clicked().connect([this,package]{launch_quick_app(package);});
            auto* edit=Gtk::manage(new Gtk::Button("Edit")); row->pack_start(*edit,Gtk::PACK_SHRINK);
            edit->signal_clicked().connect([this,i]{edit_quick_launch_package(i);});
            auto* remove=Gtk::manage(new Gtk::Button("Delete")); row->pack_start(*remove,Gtk::PACK_SHRINK);
            remove->signal_clicked().connect([this,i]{delete_quick_launch_package(i);});
            quick_launch_list.pack_start(*row,Gtk::PACK_SHRINK);
        }
        if(settings.quick_launch_packages.empty()){
            auto* empty=Gtk::manage(new Gtk::Label("Add any installed app by entering its Android package ID above."));
            empty->set_xalign(0.0f); quick_launch_list.pack_start(*empty,Gtk::PACK_SHRINK);
        }
        quick_launch_list.show_all_children();
    }
    void launch_quick_app(const std::string& package){
        if (stopping) {
            launch_after_stop = package;
            notify("Android is stopping; " + package + " will launch automatically when it is ready.");
            return;
        }
        if (active_serial.empty()) {
            start_device(package);
            return;
        }
        if (!device_ready) {
            {
                std::lock_guard<std::mutex> lock(quick_launch_mutex);
                if (!device_ready) {
                    if (std::find(queued_quick_launch_packages.begin(), queued_quick_launch_packages.end(), package) == queued_quick_launch_packages.end())
                        queued_quick_launch_packages.push_back(package);
                    notify("Android is starting; " + package + " will launch when it is ready.");
                    return;
                }
            }
        }
        const std::string sdk=sdk_entry.get_text(),home=avd_entry.get_text(),serial=active_serial;
        async("Launching "+package+"…",[sdk,home,serial,package]{
            const auto environment=gamebox::sdk_environment(read_env(),sdk,home);
            const auto adb=gamebox::find_tool(sdk,"adb").string();
            run({adb,"-s",serial,"shell","monkey","-p",package,"1"},environment);
        });
    }
    void log(const std::string& s){auto b=activity.get_buffer();b->insert(b->end(),s+"\n");auto end=b->end();activity.scroll_to(end);}
    void log_from_worker(const std::string& message){Glib::signal_idle().connect_once([this,message]{log(message);});}
    void begin_image_progress(){image_progress_active=true;image_progress_has_percent=false;image_progress.set_fraction(0.0);image_progress.set_text("Starting download…");image_progress_pulse.disconnect();image_progress_pulse=Glib::signal_timeout().connect([this]{if(!image_progress_active)return false;if(!image_progress_has_percent.load())image_progress.pulse();return true;},180);}
    void finish_image_progress(bool success){image_progress_active=false;if(success){image_progress.set_fraction(1.0);image_progress.set_text("Installed — create the AVD next");}else image_progress.set_text("Install failed — see Activity log");}
    void notify(const std::string& message){status.set_text(message);}
    void choose_directory(Gtk::Entry& entry,const std::string& title){Gtk::FileChooserDialog dialog(*this,title,Gtk::FILE_CHOOSER_ACTION_SELECT_FOLDER);dialog.add_button("Cancel",Gtk::RESPONSE_CANCEL);dialog.add_button("Select",Gtk::RESPONSE_OK);if(dialog.run()==Gtk::RESPONSE_OK)entry.set_text(dialog.get_filename());}
    void choose_apk(){Gtk::FileChooserDialog dialog(*this,"Choose Android APK",Gtk::FILE_CHOOSER_ACTION_OPEN);dialog.add_button("Cancel",Gtk::RESPONSE_CANCEL);dialog.add_button("Open",Gtk::RESPONSE_OK);auto filter=Gtk::FileFilter::create();filter->set_name("Android packages (*.apk)");filter->add_pattern("*.apk");dialog.add_filter(filter);if(dialog.run()==Gtk::RESPONSE_OK)apk_entry.set_text(dialog.get_filename());}
    void async(const std::string& label, std::function<void()> fn) {
        notify(label);
        log("Started: " + label);
        save();
        std::thread([this, label, fn = std::move(fn)] {
            try {
                fn();
                Glib::signal_idle().connect_once([this, label] {
                    notify(label + " Done.");
                    log("Completed: " + label);
                });
            } catch (const std::exception& error) {
                const std::string message = error.what();
                Glib::signal_idle().connect_once([this, label, message] {
                    refresh_sdk_status();
                    notify("Action failed.");
                    log("Failed: " + label + " — " + message);
                    Gtk::MessageDialog dialog(*this, message, false, Gtk::MESSAGE_ERROR, Gtk::BUTTONS_OK, true);
                    dialog.run();
                });
            }
        }).detach();
    }
    void refresh_devices(const std::string& preferred = {}) {
        const std::string sdk = sdk_entry.get_text(), home = avd_entry.get_text();
        async("Reading available devices…", [this, sdk, home, preferred] {
            auto output = run({gamebox::find_tool(sdk, "emulator").string(), "-list-avds"},
                              gamebox::sdk_environment(read_env(), sdk, home));
            std::vector<std::string> names;
            std::istringstream input(output);
            std::string name;
            while (std::getline(input, name)) if (!name.empty()) names.push_back(name);
            Glib::signal_idle().connect_once([this, names, home, preferred] {
                avd_combo.remove_all();
                for (const auto& item : names) avd_combo.append(item);
                int selected = -1;
                if (!preferred.empty()) {
                    for (std::size_t i = 0; i < names.size(); ++i)
                        if (names[i] == preferred && gamebox::avd_api_level(gamebox::avd_config(home, names[i])) >= minimum_android_api) {
                            selected = static_cast<int>(i);
                            break;
                        }
                }
                if (selected < 0) {
                    for (std::size_t i = 0; i < names.size(); ++i) {
                        if (gamebox::avd_api_level(gamebox::avd_config(home, names[i])) >= minimum_android_api) {
                            selected = static_cast<int>(i);
                            break;
                        }
                    }
                }
                if (selected < 0 && !names.empty()) selected = 0;
                if (selected >= 0) avd_combo.set_active(selected);
                const bool has_android_12_or_newer = std::any_of(names.begin(), names.end(), [&home](const auto& item) {
                    return gamebox::avd_api_level(gamebox::avd_config(home, item)) >= minimum_android_api;
                });
                notify(has_android_12_or_newer
                    ? "Found " + std::to_string(names.size()) + " AVD(s); Android 12 or newer is selected."
                    : "No Android 12+ AVD found. Install the API 31 or newer image and create one.");
            });
        });
    }
    void start_device(std::string launch_package = {}) {
        const std::string name = avd_combo.get_active_text();
        if (name.empty()) { notify("Select an AVD first."); return; }
        if (emulator_pid > 0) { notify("The emulator is already running."); return; }
        if (supervisor.joinable()) supervisor.join();
        const std::string sdk = sdk_entry.get_text(), home = avd_entry.get_text();
        const bool hardware_keyboard = settings.hardware_keyboard;
        const bool landscape = settings.landscape;
        const bool low_latency = settings.low_latency;
        const int display_resolution = settings.display_resolution;
        const int max_fps = settings.max_fps;
        try {
            if (gamebox::avd_api_level(gamebox::avd_config(home, name)) < minimum_android_api) {
                const std::string message = "Android 12 (API 31) or newer is recommended for reliable audio forwarding. Set the image package to system-images;android-31;google_apis_playstore;x86_64 or newer, install the image, create an Android 12+ AVD, and select it here.";
                notify("Select an Android 12+ (API 31+) AVD.");
                Gtk::MessageDialog dialog(*this, message, false, Gtk::MESSAGE_INFO, Gtk::BUTTONS_OK, true);
                dialog.run();
                return;
            }
            auto environment = gamebox::sdk_environment(read_env(), sdk, home);
            gamebox::configure_avd(gamebox::avd_config(home, name), hardware_keyboard, landscape, display_resolution);
            const auto emulator = gamebox::find_tool(sdk, "emulator").string();
            notify("Checking hardware acceleration…");
            log("Checking KVM hardware acceleration for smooth gameplay…");
            std::string acceleration;
            try {
                acceleration = run({emulator, "-accel-check"}, environment);
            } catch (const std::exception& error) {
                throw std::runtime_error(std::string("Fast Android gameplay requires KVM hardware acceleration. Check that virtualization is enabled and /dev/kvm is accessible to this app. Emulator check: ") + error.what());
            }
            if (!gamebox::kvm_acceleration_available(acceleration))
                throw std::runtime_error("Fast Android gameplay requires KVM hardware acceleration. Check that virtualization is enabled and /dev/kvm is accessible to this app. Emulator check: " + acceleration);
            log("KVM is ready. Starting Android at " + std::to_string(display_resolution) + "p and up to " + std::to_string(max_fps) + " FPS.");
            const auto adb = gamebox::find_tool(sdk, "adb").string();
            const auto scrcpy = gamebox::find_executable("scrcpy", environment.at("PATH")).string();
            const auto existing = gamebox::emulator_serials(run({adb, "devices"}, environment));
            const int port = gamebox::next_emulator_port(existing);
            const std::string serial = "emulator-" + std::to_string(port);
            const auto args = gamebox::emulator_arguments(name, port);
            stopping = false;
            device_ready = false;
            {
                std::lock_guard<std::mutex> lock(quick_launch_mutex);
                queued_quick_launch_packages.clear();
            }
            const pid_t child = spawn_in_group(emulator, args, environment, 0);
            if (child < 0) throw std::runtime_error("Could not start Android Emulator.");
            emulator_pid = child;
            process_group = child;
            active_serial = serial;
            active_avd_name = name;
            stop_button.set_sensitive(true);
            notify("Starting Android 12+ on " + serial + "…");
            supervisor = std::thread([this, child, adb, scrcpy, environment, serial, name, launch_package, display_resolution, max_fps, landscape, low_latency] {
                supervise_device(child, adb, scrcpy, environment, serial, name, launch_package,
                                 display_resolution, max_fps, landscape, low_latency);
            });
        } catch (const std::exception& error) {
            notify("Could not start emulator — check the Activity log.");
            log(std::string("Start failed: ") + error.what());
            Gtk::MessageDialog dialog(*this, error.what(), false, Gtk::MESSAGE_ERROR, Gtk::BUTTONS_OK, true);
            dialog.run();
        }
    }

    void stop_device() {
        if (emulator_pid > 0) {
            stopping = true;
            device_ready = false;
            notify("Stopping Android and closing its screen…");
        }
    }

    void stop_all_running_avds() {
        stopping = true;
        const std::string sdk = sdk_entry.get_text(), home = avd_entry.get_text();
        const auto environment = gamebox::sdk_environment(read_env(), sdk, home);
        try {
            std::string adb;
            try { adb = gamebox::find_tool(sdk, "adb").string(); }
            catch (const std::exception&) { adb = gamebox::find_executable("adb", environment.at("PATH")).string(); }
            const auto serials = gamebox::emulator_serials(run({adb, "devices"}, environment));
            for (const auto& serial : serials) {
                try { run({adb, "-s", serial, "emu", "kill"}, environment); }
                catch (const std::exception&) {
                    // Continue shutting down other emulator instances if one is already offline.
                }
            }
        } catch (const std::exception&) {
            // ADB may be unavailable; the app-owned process group is still stopped below.
        }
        const pid_t group = process_group.exchange(0);
        terminate_process_group(group);
        terminate_android_emulator_processes();
        if (supervisor.joinable()) supervisor.join();
        emulator_pid = -1;
        active_serial.clear();
        active_avd_name.clear();
        stop_button.set_sensitive(false);
        notify("All running AVDs stopped.");
    }

    void supervise_device(pid_t child, const std::string& adb, const std::string& scrcpy,
                          const std::map<std::string, std::string>& environment,
                          const std::string& serial, const std::string& avd_name,
                          const std::string& launch_package, int display_resolution,
                          int max_fps, bool landscape, bool low_latency) {
        std::string failure;
        pid_t viewer = -1;
        bool emulator_exited = false;
        bool viewer_reaped = false;
        int emulator_status = 0;
        int viewer_status = 0;
        try {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::minutes(3);
            bool booted = false;
            while (!stopping && std::chrono::steady_clock::now() < deadline) {
                if (child_has_exited(child)) { emulator_exited = true; break; }
                std::string completed;
                try {
                    completed = trim_output(run({adb, "-s", serial, "shell", "getprop", "sys.boot_completed"}, environment));
                } catch (const std::exception&) {
                    // ADB reports an error until the hidden emulator finishes booting.
                }
                if (completed == "1") {
                    const auto api = trim_output(run({adb, "-s", serial, "shell", "getprop", "ro.build.version.sdk"}, environment));
                    if (api.empty() || std::stoi(api) < minimum_android_api)
                        throw std::runtime_error("The new AVD booted Android API " + (api.empty() ? std::string("unknown") : api) + ", which is too old for the recommended audio setup. Android 12 (API 31) or newer is required.");
                    const int rotation = landscape ? 1 : 0;
                    const int short_edge = display_resolution;
                    const int long_edge = display_resolution * 16 / 9;
                    const int density = display_resolution == 720 ? 160 : 240;
                    run({adb, "-s", serial, "shell", "wm", "size",
                         std::to_string(short_edge) + "x" + std::to_string(long_edge)}, environment);
                    run({adb, "-s", serial, "shell", "wm", "density", std::to_string(density)}, environment);
                    run({adb, "-s", serial, "shell", "wm", "set-ignore-orientation-request", "true"}, environment);
                    run({adb, "-s", serial, "shell", "wm", "fixed-to-user-rotation", "enabled"}, environment);
                    run({adb, "-s", serial, "shell", "wm", "user-rotation", "lock", std::to_string(rotation)}, environment);
                    const auto fixed_rotation = trim_output(run(
                        {adb, "-s", serial, "shell", "wm", "fixed-to-user-rotation"}, environment));
                    const auto user_rotation = trim_output(run(
                        {adb, "-s", serial, "shell", "wm", "user-rotation"}, environment));
                    const auto ignored_orientation = trim_output(run(
                        {adb, "-s", serial, "shell", "wm", "get-ignore-orientation-request"}, environment));
                    if (fixed_rotation != "enabled" || user_rotation != "lock " + std::to_string(rotation) ||
                        ignored_orientation.find("ignoreOrientationRequest true") == std::string::npos)
                        throw std::runtime_error("Android did not apply the requested fixed screen orientation.");
                    try {
                        const auto home_result = trim_output(run(
                            {adb, "-s", serial, "shell", "cmd", "package", "resolve-activity", "--brief",
                             "-a", "android.intent.action.MAIN", "-c", "android.intent.category.HOME"}, environment));
                        const auto line_start = home_result.find_last_of("\r\n");
                        const auto home_component = trim_output(home_result.substr(
                            line_start == std::string::npos ? 0 : line_start + 1));
                        const auto package_separator = home_component.find('/');
                        if (package_separator != std::string::npos) {
                            const auto home_package = home_component.substr(0, package_separator);
                            if (is_valid_package_id(home_package)) {
                                run({adb, "-s", serial, "shell", "am", "force-stop", home_package}, environment);
                                run({adb, "-s", serial, "shell", "am", "start", "-W", "-a",
                                     "android.intent.action.MAIN", "-c", "android.intent.category.HOME"}, environment);
                            }
                        }
                    } catch (const std::exception& error) {
                        log_from_worker(std::string("Could not refresh the Android home screen: ") + error.what());
                    }
                    log_from_worker(std::string("Forced Android display and app windows to ") +
                                    (landscape ? "landscape" : "portrait") + ".");
                    booted = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::seconds(1));
            }
            if (!booted && !stopping && !emulator_exited)
                failure = "Timed out waiting for Android to boot. Check the emulator log and try again.";
            if (booted && !stopping) {
                // Let package setup settle, then confirm the screen viewer stays alive before
                // opening a game. Some games put a heavy load on the emulator during startup.
                for (int attempt = 0; attempt < 10 && !stopping; ++attempt)
                    std::this_thread::sleep_for(std::chrono::milliseconds(100));

                if (!stopping) {
                    viewer = spawn_in_group(scrcpy,
                        gamebox::scrcpy_arguments(serial, display_resolution, max_fps, landscape, low_latency),
                        environment, child);
                    if (viewer < 0) throw std::runtime_error("Could not start the scrcpy screen viewer.");
                    for (int attempt = 0; attempt < 15 && !stopping; ++attempt) {
                        if (child_has_exited(child)) { emulator_exited = true; break; }
                        const pid_t viewer_result = waitpid(viewer, &viewer_status, WNOHANG);
                        if (viewer_result == viewer) { viewer_reaped = true; break; }
                        if (viewer_result < 0 && errno != EINTR) {
                            viewer_reaped = true;
                            viewer_status = 0;
                            break;
                        }
                        std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    }
                    if (emulator_exited && !stopping)
                        failure = "Android Emulator stopped while the screen viewer was starting.";
                    if (viewer_reaped && WIFEXITED(viewer_status) && WEXITSTATUS(viewer_status) != 0 && !stopping)
                        failure = "scrcpy could not display the emulator. Check that scrcpy and Android platform-tools are installed.";

                    if (!stopping && !emulator_exited && !viewer_reaped) {
                        Glib::signal_idle().connect_once([this, child] {
                            if (emulator_pid == child) notify("Emulator running windowed with side controls hidden.");
                        });

                        bool first_batch = true;
                        while (!stopping) {
                            std::vector<std::string> packages_to_launch;
                            if (first_batch && !launch_package.empty()) packages_to_launch.push_back(launch_package);
                            first_batch = false;
                            {
                                std::lock_guard<std::mutex> lock(quick_launch_mutex);
                                for (const auto& package : queued_quick_launch_packages) {
                                    if (std::find(packages_to_launch.begin(), packages_to_launch.end(), package) == packages_to_launch.end())
                                        packages_to_launch.push_back(package);
                                }
                                queued_quick_launch_packages.clear();
                                if (packages_to_launch.empty()) {
                                    device_ready = true;
                                    break;
                                }
                            }
                            for (const auto& package : packages_to_launch) {
                                if (stopping) break;
                                try {
                                    const auto output = run({adb, "-s", serial, "shell", "monkey", "-p", package, "1"}, environment);
                                    if (output.find("No activities found to run") != std::string::npos)
                                        throw std::runtime_error("Android found no launchable activity for " + package + ". Check that the app is installed.");
                                    log_from_worker("Quick Launch started " + package + ".");
                                } catch (const std::exception& error) {
                                    const std::string message = error.what();
                                    Glib::signal_idle().connect_once([this, package, message] {
                                        const std::string status_message = "Could not launch " + package + "; Android is running.";
                                        notify(status_message);
                                        log("Quick Launch failed for " + package + " — " + message);
                                    });
                                }
                            }
                        }

                        while (!stopping) {
                            if (child_has_exited(child)) { emulator_exited = true; break; }
                            const pid_t viewer_result = waitpid(viewer, &viewer_status, WNOHANG);
                            if (viewer_result == viewer) { viewer_reaped = true; break; }
                            if (viewer_result < 0 && errno != EINTR) {
                                viewer_reaped = true;
                                viewer_status = 0;
                                break;
                            }
                            std::this_thread::sleep_for(std::chrono::milliseconds(100));
                        }
                        if (emulator_exited && !stopping)
                            failure = "Android Emulator stopped while the screen viewer was open.";
                        if (viewer_reaped && WIFEXITED(viewer_status) && WEXITSTATUS(viewer_status) != 0 && !stopping)
                            failure = "scrcpy could not display the emulator. Check that scrcpy and Android platform-tools are installed.";
                    }
                }
            } else if (emulator_exited && !stopping && failure.empty()) {
                failure = "Android Emulator exited before Android finished booting.";
            }
        } catch (const std::exception& error) {
            failure = error.what();
        }

        const bool stop_was_requested = stopping;
        device_ready = false;
        stopping = true;
        try { run({adb, "-s", serial, "emu", "kill"}, environment); }
        catch (const std::exception&) {
            // Fall back to terminating the owned process group if the emulator console is unavailable.
        }
        terminate_process_group(child);
        process_group = 0;
        terminate_android_emulator_processes(avd_name);
        if (viewer > 0 && !viewer_reaped) reap_child(viewer, viewer_status);
        reap_child(child, emulator_status);
        if (viewer_reaped && WIFSIGNALED(viewer_status))
            failure += (failure.empty() ? "scrcpy crashed" : "") + std::string(" (signal ") + std::to_string(WTERMSIG(viewer_status)) + ").";
        else if (viewer_reaped && WIFEXITED(viewer_status) && WEXITSTATUS(viewer_status) != 0)
            failure += (failure.empty() ? "scrcpy exited" : "") + std::string(" (exit code ") + std::to_string(WEXITSTATUS(viewer_status)) + ").";
        if (emulator_exited && WIFSIGNALED(emulator_status))
            failure += (failure.empty() ? "Android Emulator crashed" : "") + std::string(" (signal ") + std::to_string(WTERMSIG(emulator_status)) + ").";
        else if (emulator_exited && WIFEXITED(emulator_status) && WEXITSTATUS(emulator_status) != 0)
            failure += (failure.empty() ? "Android Emulator exited" : "") + std::string(" (exit code ") + std::to_string(WEXITSTATUS(emulator_status)) + ").";
        device_ready = false;
        {
            std::lock_guard<std::mutex> lock(quick_launch_mutex);
            queued_quick_launch_packages.clear();
        }
        Glib::signal_idle().connect_once([this, child, serial, avd_name, failure, stop_was_requested] {
            if (emulator_pid == child) {
                emulator_pid = -1;
                stop_button.set_sensitive(false);
            }
            if (active_serial == serial) active_serial.clear();
            if (active_avd_name == avd_name) active_avd_name.clear();
            stopping = false;
            if (stop_was_requested || failure.empty()) notify("Emulator stopped.");
            else {
                notify("Could not display emulator.");
                Gtk::MessageDialog dialog(*this, failure, false, Gtk::MESSAGE_ERROR, Gtk::BUTTONS_OK, true);
                dialog.run();
            }
            const auto package_to_restart = launch_after_stop;
            launch_after_stop.reset();
            if (package_to_restart) {
                log("Restarting Android to launch " + *package_to_restart + ".");
                start_device(*package_to_restart);
            }
        });
    }
    void install_sdk() {
        const std::string sdk = trim_text(sdk_entry.get_text());
        const std::string home = avd_entry.get_text();
        if (sdk_tools_installed(sdk)) {
            refresh_sdk_status();
            notify("Android SDK tools are already installed.");
            return;
        }
        if (!accept_license.get_active()) {
            notify("Accept Google's Android SDK license before installing SDK tools.");
            return;
        }

        const bool need_command_line_tools = !sdk_tool_available(sdk, "sdkmanager");
        const bool need_emulator = !sdk_tool_available(sdk, "emulator");
        const bool need_platform_tools = !sdk_tool_available(sdk, "adb");
        bool need_build_tools = false;
        try { latest_aapt(sdk); }
        catch (const std::exception&) { need_build_tools = true; }

        std::vector<std::string> missing;
        if (need_command_line_tools) missing.emplace_back("command-line tools");
        if (need_emulator) missing.emplace_back("emulator");
        if (need_platform_tools) missing.emplace_back("platform-tools");
        if (need_build_tools) missing.emplace_back("Android Build Tools");
        std::string components;
        for (std::size_t i = 0; i < missing.size(); ++i) {
            if (i) components += ", ";
            components += missing[i];
        }
        Gtk::MessageDialog confirm(*this,
            "Install the missing Android SDK components: " + components + "? Downloads may take several minutes.",
            false, Gtk::MESSAGE_QUESTION, Gtk::BUTTONS_YES_NO, true);
        if (confirm.run() != Gtk::RESPONSE_YES) return;

        sdk_install_button.set_label("Installing…");
        sdk_install_button.set_sensitive(false);
        async("Installing missing Android SDK tools…", [this, sdk, home, need_command_line_tools, need_emulator, need_platform_tools, need_build_tools] {
            namespace fs = std::filesystem;
            const fs::path root(sdk);
            fs::create_directories(root);
            const auto sdk_env = gamebox::sdk_environment(read_env(), sdk, home);
            std::string answers;
            for (int i = 0; i < 100; ++i) answers += "y\n";

            if (need_command_line_tools) {
                const std::string url = "https://dl.google.com/android/repository/commandlinetools-linux-15859902_latest.zip";
                const std::string expected = "4e4c464f145a7512b57d088ac6c278c03c9eea610886b35a5e0804e74eedf583";
                const fs::path archive = root / ".gamebox-commandlinetools.zip";
                const fs::path staging = root / ".gamebox-tools-staging";
                run({"curl", "--fail", "--location", "--silent", "--show-error", "--output", archive.string(), url}, sdk_env);
                const auto digest = run({"sha256sum", archive.string()}, sdk_env);
                if (digest.substr(0, 64) != expected) {
                    fs::remove(archive);
                    throw std::runtime_error("Downloaded SDK tools failed the published SHA-256 check.");
                }
                fs::remove_all(staging);
                fs::create_directories(staging);
                run({"unzip", "-q", archive.string(), "-d", staging.string()}, sdk_env);
                fs::remove(archive);
                const auto bin = staging / "cmdline-tools/bin";
                for (const auto& item : fs::directory_iterator(bin)) {
                    if (item.is_regular_file())
                        fs::permissions(item.path(), fs::perms::owner_exec | fs::perms::group_exec | fs::perms::others_exec, fs::perm_options::add);
                }
                const auto target = root / "cmdline-tools/latest";
                fs::create_directories(target.parent_path());
                fs::remove_all(target);
                fs::rename(staging / "cmdline-tools", target);
                fs::remove_all(staging);
            }

            const auto manager = gamebox::find_tool(root, "sdkmanager").string();
            std::vector<std::string> packages;
            if (need_emulator) packages.emplace_back("emulator");
            if (need_platform_tools) packages.emplace_back("platform-tools");
            if (!packages.empty()) {
                std::vector<std::string> args{manager, "--sdk_root=" + sdk};
                args.insert(args.end(), packages.begin(), packages.end());
                run(args, sdk_env, answers);
            }
            if (need_build_tools) {
                const auto build_tools = latest_build_tools_package(run({manager, "--sdk_root=" + sdk, "--list"}, sdk_env));
                run({manager, "--sdk_root=" + sdk, build_tools}, sdk_env, answers);
            }
            if (!sdk_tools_installed(root))
                throw std::runtime_error("SDK setup finished, but required tools are still missing. Check the SDK folder and Activity log.");
            Glib::signal_idle().connect_once([this] {
                refresh_sdk_status();
                refresh_devices();
            });
        });
    }
    void install_image() {
        const std::string package = image_entry.get_text();
        const std::string sdk = sdk_entry.get_text(), home = avd_entry.get_text();
        if (!accept_license.get_active()) {
            notify("Read and accept Google's Android SDK license before installing.");
            return;
        }
        try { gamebox::validate_image_package(package); }
        catch (const std::exception& error) { notify(error.what()); return; }

        begin_image_progress();
        async("Downloading and installing Android system image…", [this, sdk, home, package] {
            try {
                const auto environment = gamebox::sdk_environment(read_env(), sdk, home);
                std::string answers;
                for (int i = 0; i < 100; ++i) answers += "y\n";
                int last_percentage = -1;
                bool download_stage_logged = false;
                bool install_stage_logged = false;
                const auto on_output = [this, &last_percentage, &download_stage_logged, &install_stage_logged](const std::string& line) {
                    const auto percentage = gamebox::percentage_in_output(line);
                    if (percentage) {
                        if (*percentage == last_percentage) return;
                        last_percentage = *percentage;
                        image_progress_has_percent = true;
                        const std::string message = "Downloading Android system image: " + std::to_string(*percentage) + "%";
                        log_from_worker(message);
                        Glib::signal_idle().connect_once([this, percentage = *percentage, message] {
                            if (!image_progress_active) return;
                            image_progress.set_fraction(static_cast<double>(percentage) / 100.0);
                            image_progress.set_text(message);
                            notify(message);
                        });
                        return;
                    }

                    std::string lowercase = line;
                    std::transform(lowercase.begin(), lowercase.end(), lowercase.begin(), [](unsigned char c) {
                        return static_cast<char>(std::tolower(c));
                    });
                    if (!download_stage_logged && lowercase.find("download") != std::string::npos) {
                        download_stage_logged = true;
                        const std::string message = "Downloading the Android system image. This can take several minutes.";
                        log_from_worker(message);
                        Glib::signal_idle().connect_once([this, message] {
                            if (image_progress_active && !image_progress_has_percent.load()) {
                                image_progress.set_text("Downloading image…");
                                notify(message);
                            }
                        });
                    }
                    if (!install_stage_logged && (lowercase.find("installing") != std::string::npos || lowercase.find("unpacking") != std::string::npos)) {
                        install_stage_logged = true;
                        image_progress_has_percent = false;
                        const std::string message = "Unpacking and installing the downloaded image…";
                        log_from_worker(message);
                        Glib::signal_idle().connect_once([this, message] {
                            if (image_progress_active) {
                                image_progress.set_text("Installing image…");
                                notify(message);
                            }
                        });
                    }
                };
                const auto manager = gamebox::find_tool(sdk, "sdkmanager").string();
                run({manager, "--sdk_root=" + sdk, package}, environment, answers, on_output);
                Glib::signal_idle().connect_once([this] { finish_image_progress(true); });
                log_from_worker("Android system image is ready. Click Create AVD next.");
            } catch (...) {
                Glib::signal_idle().connect_once([this] { finish_image_progress(false); });
                throw;
            }
        });
    }
    void create_avd() {
        Gtk::Dialog dialog("Create Android 12+ AVD", *this);
        Gtk::Entry entry;
        entry.set_text("GameboxAndroid12");
        dialog.get_content_area()->pack_start(entry);
        dialog.add_button("Cancel", Gtk::RESPONSE_CANCEL);
        dialog.add_button("Create", Gtk::RESPONSE_OK);
        dialog.show_all();
        if (dialog.run() != Gtk::RESPONSE_OK) return;
        const std::string name = entry.get_text(), package = image_entry.get_text();
        const std::string sdk = sdk_entry.get_text(), home = avd_entry.get_text();
        const bool hardware_keyboard = settings.hardware_keyboard;
        const bool landscape = settings.landscape;
        const int display_resolution = settings.display_resolution;
        if (name.empty() || name.find('/') != std::string::npos) {
            notify("Enter a valid AVD name.");
            return;
        }
        try { gamebox::validate_image_package(package); }
        catch (const std::exception& error) { notify(error.what()); return; }
        if (image_api_level(package) < minimum_android_api) {
            notify("Choose an Android 12 (API 31) or newer system image to create the game AVD.");
            return;
        }
        async("Creating Android 12+ AVD…", [this, name, package, sdk, home, hardware_keyboard, landscape, display_resolution] {
            run({gamebox::find_tool(sdk, "avdmanager").string(), "create", "avd", "-n", name,
                 "-k", package, "-d", "pixel_2", "-f"},
                gamebox::sdk_environment(read_env(), sdk, home));
            gamebox::configure_avd(gamebox::avd_config(home, name), hardware_keyboard, landscape, display_resolution);
            Glib::signal_idle().connect_once([this, name] { refresh_devices(name); });
        });
    }
    void install_apk(){
        if (active_serial.empty()) { notify("Start the Android 12+ AVD before installing an APK."); return; }
        std::filesystem::path apk(std::string(apk_entry.get_text()));
        std::string sdk=sdk_entry.get_text(),home=avd_entry.get_text(),serial=active_serial;
        try{gamebox::validate_apk(apk);}catch(const std::exception&e){notify(e.what());return;}
        async("Installing APK on Android 12+…",[this,apk,sdk,home,serial]{
            auto e=gamebox::sdk_environment(read_env(),sdk,home);
            const auto manager=gamebox::find_tool(sdk,"sdkmanager").string();
            std::string answers;for(int i=0;i<100;++i)answers+="y\n";
            const auto build_tools_package=latest_build_tools_package(run({manager,"--sdk_root="+sdk,"--list"},e));
            run({manager,"--sdk_root="+sdk,build_tools_package},e,answers);
            if(!has_build_tools(sdk))throw std::runtime_error("Android Build Tools installation completed, but no aapt executable was found under "+(std::filesystem::path(sdk)/"build-tools").string()+". Confirm the SDK folder and accepted Android SDK licenses.");
            const auto aapt=latest_aapt(sdk).string();
            std::string adb=gamebox::find_tool(sdk,"adb").string();
            auto package=package_name_from_badging(run({aapt,"dump","badging",apk.string()},e));
            run({adb,"-s",serial,"install","-r",apk.string()},e);
            run({adb,"-s",serial,"shell","monkey","-p",package,"1"},e);
            Glib::signal_idle().connect_once([this,package]{
                if(std::find(settings.quick_launch_packages.begin(),settings.quick_launch_packages.end(),package)==settings.quick_launch_packages.end()){
                    settings.quick_launch_packages.push_back(package);
                    save();
                    refresh_quick_launch();
                }
            });
        });
    }
};
}

int main(int argc, char** argv) {
    struct sigaction action{};
    action.sa_handler = handle_shutdown_signal;
    sigemptyset(&action.sa_mask);
    sigaction(SIGINT, &action, nullptr);
    sigaction(SIGTERM, &action, nullptr);
    auto app = Gtk::Application::create(argc, argv, "org.androidgamebox.desktop");
    GameboxWindow window(app);
    return app->run(window);
}
