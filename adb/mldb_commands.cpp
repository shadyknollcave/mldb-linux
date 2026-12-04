#include "mldb_commands.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <poll.h>
#include <sys/stat.h>
#include <termios.h>
#include <unistd.h>

#include <atomic>
#include <thread>

#include <algorithm>
#include <string>
#include <vector>

#include <android-base/file.h>
#include <android-base/parseint.h>
#include <android-base/stringprintf.h>
#include <android-base/strings.h>

#include "adb_client.h"
#include "adb_io.h"
#include "adb_utils.h"
#include "commandline.h"
#include "file_sync_service.h"
#include "shell_service.h"
#include "sysdeps.h"
#include "transport.h"

int read_and_dump(int fd, bool use_shell_protocol, StandardStreamsCallbackInterface* callback);

namespace {

unsigned daemon_compat() {
    static unsigned compat = 0;
    if (compat != 0) return compat;

    compat = kMldbDefaultDaemonCompat;
    FeatureSet features;
    std::string error;
    if (!adb_get_feature_set(&features, &error)) {
        fprintf(stderr, "error: %s\n", error.c_str());
        exit(1);
    }
    const size_t prefix_len = strlen(kFeatureMlCompatPrefix);
    for (const std::string& f : features) {
        unsigned value;
        if (f.compare(0, prefix_len, kFeatureMlCompatPrefix) == 0 &&
            android::base::ParseUint(f.substr(prefix_len), &value)) {
            compat = value;
            break;
        }
    }
    if (compat > 2999) {
        fprintf(stderr, "error: The device requires that you use a newer version of the mldb client\n");
        exit(1);
    }
    return compat;
}

bool require_compat(unsigned min) {
    if (daemon_compat() >= min) return true;
    fprintf(stderr,
            "error: This feature/command requires a newer version of the device software\n");
    return false;
}

std::string join_escaped(int argc, const char** argv) {
    std::string out;
    for (int i = 0; i < argc; ++i) {
        if (!out.empty()) out += ' ';
        out += escape_arg(argv[i]);
    }
    return out;
}

int run_service(const std::string& service, bool shell_protocol) {
    std::string error;
    int fd = adb_connect(service, &error);
    if (fd < 0) {
        fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }
    int rc = read_and_dump(fd, shell_protocol, &DEFAULT_STANDARD_STREAMS_CALLBACK);
    adb_close(fd);
    return rc;
}

// "<service>v2:" + escaped args, answered with shell-protocol framing. min_compat is the
// lowest daemon compat level the Windows client accepts for the command.
struct V2Command {
    const char* name;
    const char* service;
    unsigned min_compat;
};

const V2Command kV2Commands[] = {
    {"get-name", "get-namev2:", 2054},
    {"get-standby", "get-standbyv2:", 2057},
    {"tls-cert-list", "tls_cert_listv2:", 2051},
    {"tls-cert-remove", "tls_cert_removev2:", 2051},
    {"notify", "notifyv2:", 2060},
    {"fsnotify", "fsnotifyv2:", 2060},
    {"controller", "controllerv2:", 2021},
    {"reset-headpose", "reset-headposev2:", 2023},
    {"battery", "batteryv2:", 2037},
    {"df", "dfv2:", 2038},
    {"eula", "eulav2:", 2044},
    {"perf", "perfv2:", 2028},
    {"audiocapture", "audiocapturev2:", 2047},
    {"audioplayer", "audioplayerv2:", 2047},
    {"rtsp-token", "rtsptokenv2:", 2052},
    {"ping", "pingv2:", 2034},
    {"ping-response", "ping-responsev2:", 2061},
    {"ifconfig", "ifconfigv2:", 2009},
    {"top", "topv2:", 2041},
    {"date", "datev2:", 2050},
    {"getcompat", "getcompatv2:", 2031},
};

// Commands whose service name is the command name itself plus "v2:".
int access_command(int argc, const char** argv) {
    const std::string name = argv[0];
    const unsigned compat = daemon_compat();
    if (compat > 2043) {
        if (name == "cloudlogin" || name == "setpin") {
            fprintf(stderr, "Permission denied.\n");
            return 1;
        }
        if (name == "oobestatus") {
            fprintf(stderr, "error: oobestatus has been replaced by access-status\n");
            return 1;
        }
    } else if (!require_compat(2019)) {
        return 1;
    }
    if (name == "lock" && !require_compat(2040)) return 1;
    return run_service(name + "v2:" + join_escaped(argc - 1, argv + 1), true);
}

int list_command(int argc, const char** argv, const char* v1, const char* v2, unsigned v2_above) {
    if (argc > 2 || (argc == 2 && strcmp(argv[1], "-j") != 0)) {
        fprintf(stderr, "error: Unrecognized argument '%s'\n", argv[argc - 1]);
        return 1;
    }
    const bool use_v2 = daemon_compat() > v2_above;
    std::string service = use_v2 ? v2 : v1;
    if (argc == 2) service += argv[1];
    return run_service(service, use_v2);
}

int mlma_command(int argc, const char** argv) {
    if (!require_compat(2018)) return 1;
    const char* service = daemon_compat() > 2028 ? "mcav2:" : "mlmav2:";
    return run_service(service + join_escaped(argc - 1, argv + 1), true);
}

int uninstall_command(int argc, const char** argv) {
    if (argc < 2) {
        fprintf(stderr, "error: Package name not specified\n");
        return 1;
    }
    if (argc > 2) {
        fprintf(stderr, "error: Unexpected argument '%s'\n", argv[2]);
        return 1;
    }
    const bool use_v2 = daemon_compat() > 1000;
    return run_service(std::string(use_v2 ? "uninstallv2:" : "uninstall:") + argv[1], use_v2);
}

int getprop_command(int argc, const char** argv) {
    if (argc > 2) {
        fprintf(stderr, "error: Unexpected argument '%s'\n", argv[2]);
        return 1;
    }
    return run_service(std::string("getprop:") + (argc == 2 ? argv[1] : ""), false);
}

// Points the client at the Guardian transport of the selected (or only) device. The Guardian
// interface is registered under "<serial>-guardian"; see usb.h.
bool select_guardian_transport() {
    const char* serial = nullptr;
    adb_get_transport(nullptr, &serial, nullptr);
    static std::string target;
    if (serial) {
        target = serial;
        if (!android::base::EndsWith(target, kGuardianSerialSuffix)) target += kGuardianSerialSuffix;
    } else {
        std::string devices, error;
        if (!adb_query("host:devices", &devices, &error)) {
            fprintf(stderr, "error: %s\n", error.c_str());
            return false;
        }
        int found = 0;
        for (const std::string& line : android::base::Split(devices, "\n")) {
            const std::string s = line.substr(0, line.find('\t'));
            if (android::base::EndsWith(s, kGuardianSerialSuffix)) {
                target = s;
                ++found;
            }
        }
        if (found != 1) {
            fprintf(stderr, found ? "error: more than one Guardian device; use -s SERIAL\n"
                                  : "error: no Guardian device found\n");
            return false;
        }
    }
    adb_set_transport(kTransportAny, target.c_str(), 0);
    return true;
}

// guardian-<sub> ID  ->  "<sub>:ID" on the Guardian transport, shell-protocol reply.
int guardian_command(int argc, const char** argv) {
    if (argc < 2) {
        fprintf(stderr, "error: Sentinel ID not specified\n");
        return 1;
    }
    if (argc > 2) {
        fprintf(stderr, "error: Unrecognized argument '%s'\n", argv[2]);
        return 1;
    }
    if (!select_guardian_transport()) return 1;
    return run_service(std::string(argv[0] + strlen("guardian-")) + ":" + argv[1], true);
}

int raw_service_command(int argc, const char** argv) {
    if (argc < 2 || argc > 3 || (argc == 3 && strcmp(argv[2], "--shell-protocol") != 0)) {
        fprintf(stderr, "usage: mldb raw-service <service> [--shell-protocol]\n");
        return 1;
    }
    return run_service(argv[1], argc == 3);
}

// Sync areas: Magic Leap scopes file transfer to a package or to one of these fixed areas.
constexpr const char* kDocumentsArea = "35f405ce-8e56-473a-ad51-be0ba75cfc68";
constexpr const char* kInstallArea = "af8816ed-7b4d-4aeb-b87c-79d85f91214e";

std::string join_raw(const std::vector<std::string>& args, bool* has_space) {
    std::string out;
    *has_space = false;
    for (const std::string& a : args) {
        if (!out.empty()) out += ' ';
        out += a;
        if (a.find(' ') != std::string::npos) *has_space = true;
    }
    return out;
}

std::string join_escaped(const std::vector<std::string>& args) {
    std::string out;
    for (const std::string& a : args) {
        if (!out.empty()) out += ' ';
        out += escape_arg(a);
    }
    return out;
}

// mldb log [-c] [-d] [-v FORMAT] [-t N] [-T N] [FILTERSPEC...]
// Options pass through to the device raw. MLDB_LOG_FORMAT (comma separated) adds -v options
// first and MLDB_LOG_TAGS / ANDROID_LOG_TAGS is appended, as in the Windows client.
int log_command(int argc, const char** argv) {
    if (!require_compat(2003)) return 1;
    std::vector<std::string> args;
    const char* formats = getenv("MLDB_LOG_FORMAT");
    if (!formats || !*formats) formats = getenv("MLDB_LOGCAT_FORMAT");
    if (formats && *formats) {
        for (const std::string& f : android::base::Split(formats, ",")) {
            args.push_back("-v");
            args.push_back(f);
        }
    }
    for (int i = 1; i < argc; ++i) {
        if (strchr(argv[i], ' ')) {
            fprintf(stderr, "error: Space not allowed in argument '%s'\n", argv[i]);
            return 1;
        }
        args.push_back(argv[i]);
    }
    const char* tags = getenv("MLDB_LOG_TAGS");
    if (!tags) tags = getenv("ANDROID_LOG_TAGS");
    if (tags) args.push_back(tags);
    bool has_space;
    return run_service("logv2:" + join_raw(args, &has_space), true);
}

// mldb terminate [-f] PKG [COMP]  ->  "terminatev2:[-f ]PKG[ COMP]"
int terminate_command(int argc, const char** argv) {
    if (!require_compat(1003)) return 1;
    std::string force, pkg, comp;
    for (int i = 1; i < argc; ++i) {
        if (argv[i][0] == '-') {
            if (strcmp(argv[i], "-f") != 0) {
                fprintf(stderr, "error: Unrecognized option '%s'\n", argv[i]);
                return 1;
            }
            force = "-f ";
        } else if (pkg.empty()) {
            pkg = argv[i];
        } else if (comp.empty()) {
            comp = argv[i];
        } else {
            fprintf(stderr, "error: Unexpected argument '%s'\n", argv[i]);
            return 1;
        }
    }
    if (pkg.empty()) {
        fprintf(stderr, "error: Package name not specified\n");
        return 1;
    }
    return run_service("terminatev2:" + force + pkg + (comp.empty() ? "" : " " + comp), true);
}

// mldb launch [-f] [-i VALUE] [-w] [-x] [-v NAME=VALUE]... [--auto-net-privs] PKG [COMP]
// Options pass through to the device. The debugger options (-d, -p PORT) are not ported.
int launch_command(int argc, const char** argv) {
    if (argc < 2) {
        fprintf(stderr, "error: Package name not specified\n");
        return 1;
    }
    const unsigned compat = daemon_compat();
    std::vector<std::string> args;
    std::string pkg, comp;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a[0] != '-') {
            if (pkg.empty()) {
                pkg = a;
            } else if (comp.empty()) {
                comp = a;
            } else {
                fprintf(stderr, "error: Unexpected argument '%s'\n", argv[i]);
                return 1;
            }
            continue;
        }
        if (a == "-d" || a == "-p") {
            fprintf(stderr, "error: launch %s (debugging with gdbserver) is not ported to Linux yet\n",
                    argv[i]);
            return 1;
        }
        unsigned min = 0;
        bool takes_value = false;
        if (a == "-f") {
        } else if (a == "-i") {
            min = 2025, takes_value = true;
        } else if (a == "-w") {
            min = 2004;
        } else if (a == "-x") {
            min = 2033;
        } else if (a == "-v") {
            min = 2006, takes_value = true;
        } else if (a == "--auto-net-privs") {
            min = 2045;
        } else {
            fprintf(stderr, "error: Unrecognized option '%s'\n", argv[i]);
            return 1;
        }
        if (!require_compat(min)) return 1;
        args.push_back(a);
        if (takes_value) {
            if (++i >= argc) {
                fprintf(stderr, a == "-i" ? "error: Missing argument for -i option\n"
                                          : "error: Missing environment variable for -v option\n");
                return 1;
            }
            args.push_back(argv[i]);
        }
    }
    if (pkg.empty()) {
        fprintf(stderr, "error: Package name not specified\n");
        return 1;
    }
    args.push_back(pkg);
    if (!comp.empty()) args.push_back(comp);

    const bool v2 = compat > 1000;
    std::string joined;
    if (compat > 2024) {
        joined = join_escaped(args);
    } else {
        bool has_space;
        joined = join_raw(args, &has_space);
        if (has_space) {
            fprintf(stderr, "error: Space not supported in argument\n");
            return 1;
        }
    }
    return run_service((v2 ? "launchv2:" : "launch:") + joined, v2);
}

// Receives a capture. Both streams are discarded until a line of 33 '#'. After it, stdout carries
// status text ("Recording video", "Uploading video (N bytes)...", device log noise), then
// "\x01N\x01" and exactly N bytes of the captured file. stderr is shown.
class CaptureCallback : public StandardStreamsCallbackInterface {
  public:
    explicit CaptureCallback(FILE* out) : out_(out) {}

    void OnStdout(const char* buffer, int length) override {
        Feed(&stdout_matched_, buffer, length,
             [this](const char* b, int n) { OnStatusOrFile(b, n); });
    }
    void OnStderr(const char* buffer, int length) override {
        Feed(&stderr_matched_, buffer, length, [](const char* b, int n) {
            fwrite(b, 1, n, stderr);
        });
    }
    int Done(int status) override {
        if (!line_.empty()) PrintStatus(line_);
        return status;
    }
    size_t received() const { return received_; }
    bool complete() const { return in_file_ && received_ == expected_; }

  private:
    // The file is framed as "\x01<decimal size>\x01<size bytes>".
    void OnStatusOrFile(const char* b, int n) {
        while (n > 0) {
            if (in_file_) {
                const size_t take = std::min<size_t>(n, expected_ - received_);
                fwrite(b, 1, take, out_);
                received_ += take;
                return;  // anything after the file is ignored
            }
            const char c = *b++;
            --n;
            if (in_size_) {
                if (c == '\x01') {
                    uint64_t size;
                    if (android::base::ParseUint(size_, &size)) {
                        expected_ = size;
                        in_file_ = true;
                    }
                    in_size_ = false;
                } else {
                    size_ += c;
                }
            } else if (c == '\x01') {
                if (!line_.empty()) PrintStatus(line_);
                line_.clear();
                size_.clear();
                in_size_ = true;
            } else if (c == '\n') {
                PrintStatus(line_);
                line_.clear();
            } else {
                line_ += c;
            }
        }
    }

    // Shows the device's status messages but not the log lines its capture service emits.
    static void PrintStatus(const std::string& line) {
        if (line.empty() || android::base::EndsWith(line, "():")) return;
        for (const char* prefix : {"ALW:", "ERR:", "WRN:", "INF:", "DBG:", "VRB:"}) {
            if (android::base::StartsWith(line, prefix)) return;
        }
        printf("%s\n", line.c_str());
        fflush(stdout);
    }

    static constexpr const char kMarker[] = "#################################\n";
    static constexpr size_t kMarkerLen = sizeof(kMarker) - 1;

    template <typename Sink>
    static void Feed(size_t* matched, const char* buffer, int length, Sink sink) {
        int i = 0;
        while (i < length && *matched < kMarkerLen) {
            *matched = (buffer[i] == kMarker[*matched]) ? *matched + 1
                       : (buffer[i] == kMarker[0])     ? 1
                                                        : 0;
            ++i;
        }
        if (i < length) sink(buffer + i, length - i);
    }

    FILE* out_;
    size_t stdout_matched_ = 0;
    size_t stderr_matched_ = 0;
    std::string line_;
    std::string size_;
    bool in_size_ = false;
    bool in_file_ = false;
    uint64_t expected_ = 0;
    uint64_t received_ = 0;
};

constexpr const char CaptureCallback::kMarker[];

// capture -w: the device records until it receives stdin. Waits for one key press (without
// needing Enter when stdin is a terminal), then sends it and closes the device's stdin, as the
// Windows client's stdin forwarding does. Gives up once the capture has finished.
void forward_stop_key(int fd, std::atomic<bool>* done) {
    const bool tty = unix_isatty(STDIN_FILENO);
    struct termios saved;
    if (tty && tcgetattr(STDIN_FILENO, &saved) == 0) {
        struct termios raw = saved;
        raw.c_lflag &= ~(ICANON | ECHO);
        raw.c_cc[VMIN] = 1;
        raw.c_cc[VTIME] = 0;
        tcsetattr(STDIN_FILENO, TCSANOW, &raw);
    }
    char key = '\n';
    bool got_key = false;
    while (!*done) {
        adb_pollfd pfd = {.fd = STDIN_FILENO, .events = POLLIN};
        if (adb_poll(&pfd, 1, 100) > 0) {
            got_key = true;  // a key, or EOF / error on stdin: stop either way
            if (unix_read(STDIN_FILENO, &key, 1) != 1) key = '\n';
            break;
        }
    }
    if (tty) tcsetattr(STDIN_FILENO, TCSANOW, &saved);
    if (!got_key) return;

    ShellProtocol protocol(fd);
    protocol.data()[0] = key;
    if (!protocol.Write(ShellProtocol::kIdStdin, 1) ||
        !protocol.Write(ShellProtocol::kIdCloseStdin, 0)) {
        fprintf(stderr, "error: failed to send the stop request to the device\n");
    }
}

// mldb capture image [-r] [-q 1080p|720p] [-b alpha|additive|hybrid] DEST.jpg
// mldb capture video [-r] [-d] [-q ...] [-b ...] [-a virtual|mixed] (-f CNT | -t SEC | -w) DEST.mp4
int capture_command(int argc, const char** argv) {
    if (!require_compat(2036)) return 1;
    if (argc < 2) {
        fprintf(stderr, "error: Missing required arguments\n");
        return 1;
    }
    if (strcmp(argv[1], "image") != 0 && strcmp(argv[1], "video") != 0) {
        fprintf(stderr, "error: Unexpected type to capture %s, expected image or video\n", argv[1]);
        return 1;
    }
    std::vector<std::string> args = {argv[1]};
    std::string dest;
    bool wait_for_key = false;
    for (int i = 2; i < argc; ++i) {
        const std::string a = argv[i];
        if (a.empty()) {
            fprintf(stderr, "error: Unexpected empty argument\n");
            return 1;
        }
        if (a[0] != '-') {
            if (!dest.empty()) {
                fprintf(stderr, "error: Unexpected argument '%s'\n", argv[i]);
                return 1;
            }
            dest = a;
        } else if (a == "-r" || a == "-d") {
            args.push_back(a);
        } else if (a == "-f" || a == "-t" || a == "-q" || a == "-b" || a == "-a") {
            if (i + 1 >= argc) {
                fprintf(stderr, "error: Missing argument of option %s\n", argv[i]);
                return 1;
            }
            args.push_back(a);
            args.push_back(argv[++i]);
        } else if (a == "-w") {
            args.push_back(a);
            wait_for_key = true;
        } else {
            fprintf(stderr, "error: Unrecognized option '%s'\n", argv[i]);
            return 1;
        }
    }
    if (dest.empty()) {
        fprintf(stderr, "error: Missing destination\n");
        return 1;
    }
    args.push_back("-s");  // stream the result back over this connection

    std::string error;
    int fd = adb_connect("capturev2:" + join_escaped(args), &error);
    if (fd < 0) {
        fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }
    FILE* out = fopen(dest.c_str(), "wb");
    if (!out) {
        fprintf(stderr, "error: Failed to open output file '%s': %s\n", dest.c_str(),
                strerror(errno));
        adb_close(fd);
        return 1;
    }
    CaptureCallback callback(out);
    std::atomic<bool> done(false);
    std::thread key_thread;
    if (wait_for_key) {
        fprintf(stderr, "Press any key to stop recording.\n");
        key_thread = std::thread(forward_stop_key, fd, &done);
    }
    int rc = read_and_dump(fd, true, &callback);
    done = true;
    if (key_thread.joinable()) key_thread.join();
    adb_close(fd);
    if (fclose(out) != 0) {
        fprintf(stderr, "error: Failed to close output file '%s'\n", dest.c_str());
        rc = 1;
    }
    if (rc != 0) {
        // The device's error message has already been shown as status text.
        adb_unlink(dest.c_str());
        return rc;
    }
    if (!callback.complete()) {
        fprintf(stderr, "error: Failed to receive output file.\n");
        adb_unlink(dest.c_str());
        return 1;
    }
    printf("%s: %" PRIu64 " bytes\n", dest.c_str(), callback.received());
    return 0;
}

// mldb install [-u] FILE.mpk: upload to the install area, then "installv2:-c [-u ]PATH".
int install_command(int argc, const char** argv) {
    bool update = false;
    const char* mpk = nullptr;
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-u")) {
            update = true;
        } else if (mpk) {
            fprintf(stderr, "error: Unrecognized argument '%s'\n", argv[i]);
            return 1;
        } else {
            mpk = argv[i];
        }
    }
    if (!mpk) {
        fprintf(stderr, "error: Package mpk file not specified\n");
        return 1;
    }
    struct stat st;
    if (stat(mpk, &st) != 0) {
        fprintf(stderr, "error: File not found: '%s'\n", mpk);
        return 1;
    }
    if (S_ISDIR(st.st_mode)) {
        fprintf(stderr, "error: Package cannot be a directory: '%s'\n", mpk);
        return 1;
    }
    if (!S_ISREG(st.st_mode)) {
        fprintf(stderr, "error: File is not a regular file or symbolic link: '%s'\n", mpk);
        return 1;
    }
    if (!require_compat(2015)) return 1;
    const bool downloads = daemon_compat() > 2034;

    std::string name = android::base::Basename(mpk);
    for (char& c : name) {
        if (c == ' ') c = '_';
    }
    const std::string device_path = (downloads ? "/data/downloads/" : "/data/local/tmp/") + name;

    mldb_set_sync_area(kInstallArea);
    const bool uploaded = mldb_sync_upload(mpk, (downloads ? name : device_path).c_str());
    mldb_set_sync_area("");
    if (!uploaded) {
        fprintf(stderr, "error: Failed to upload package file: '%s'\n", mpk);
        return 1;
    }
    return run_service(std::string("installv2:-c ") + (update ? "-u " : "") + device_path, true);
}

// Parses the "<-p PACKAGE | -D>" selector shared by push, pull and ls, removing it from args.
bool take_sync_area(std::vector<const char*>* args, std::string* area) {
    for (size_t i = 0; i < args->size(); ++i) {
        if (!strcmp((*args)[i], "-D")) {
            *area = kDocumentsArea;
            args->erase(args->begin() + i);
            return true;
        }
        if (!strcmp((*args)[i], "-p") && i + 1 < args->size()) {
            *area = (*args)[i + 1];
            args->erase(args->begin() + i, args->begin() + i + 2);
            return true;
        }
    }
    fprintf(stderr, "error: Specify -p <package> or -D (documents directory)\n");
    return false;
}

// mldb push <-p PKG | -D> [-v] LOCAL... REMOTE
// mldb pull <-p PKG | -D> [-v] [-a] REMOTE [LOCAL]
// mldb ls   <-p PKG | -D> [-l] PATH
int file_command(int argc, const char** argv) {
    const std::string cmd = argv[0];
    std::vector<const char*> args(argv + 1, argv + argc);
    std::string area;
    if (!take_sync_area(&args, &area)) return 1;

    bool copy_attrs = false;
    std::vector<const char*> paths;
    for (const char* a : args) {
        if (!strcmp(a, "-v") && cmd != "ls") {
            // The transfer progress already names each file.
        } else if (!strcmp(a, "-a") && cmd == "pull") {
            copy_attrs = true;
        } else if (!strcmp(a, "-l") && cmd == "ls") {
            // Listings are always in long format here.
        } else if (a[0] == '-' && a[1] != '\0') {
            fprintf(stderr, "error: Unrecognized option '%s'\n", a);
            return 1;
        } else {
            paths.push_back(a);
        }
    }

    mldb_set_sync_area(area);
    bool ok = false;
    if (cmd == "push") {
        if (paths.size() < 2) {
            fprintf(stderr, "error: push requires a local and a remote path\n");
            return 1;
        }
        const char* dst = paths.back();
        paths.pop_back();
        ok = do_sync_push(paths, dst, false);
    } else if (cmd == "pull") {
        if (paths.empty()) {
            fprintf(stderr, "error: Remote file path not specified\n");
            return 1;
        }
        if (paths.size() > 2) {
            fprintf(stderr, "error: Unexpected argument '%s'\n", paths[2]);
            return 1;
        }
        const char* dst = paths.size() == 2 ? paths[1] : ".";
        ok = do_sync_pull({paths[0]}, dst, copy_attrs);
    } else {
        if (paths.size() != 1) {
            fprintf(stderr, "error: ls requires one device path\n");
            return 1;
        }
        ok = do_sync_ls(paths[0]);
    }
    mldb_set_sync_area("");
    return ok ? 0 : 1;
}

// Opens a shell-protocol service, sends data as its stdin followed by close-stdin, and dumps the
// reply. Used by tls-cert-add and provision install, which take a file's contents this way.
// Each piece starts a new stdin packet (split further only if larger than a packet).
int run_service_with_stdin(const std::string& service, const std::vector<std::string>& pieces) {
    std::string error;
    int fd = adb_connect(service, &error);
    if (fd < 0) {
        fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }
    {
        ShellProtocol protocol(fd);
        bool ok = true;
        for (const std::string& data : pieces) {
            size_t sent = 0;
            while (ok && sent < data.size()) {
                const size_t n = std::min(protocol.data_capacity(), data.size() - sent);
                memcpy(protocol.data(), data.data() + sent, n);
                ok = protocol.Write(ShellProtocol::kIdStdin, n);
                sent += n;
            }
        }
        if (!ok || !protocol.Write(ShellProtocol::kIdCloseStdin, 0)) {
            fprintf(stderr, "error: failed to send data to the device\n");
            adb_close(fd);
            return 1;
        }
    }
    int rc = read_and_dump(fd, true, &DEFAULT_STANDARD_STREAMS_CALLBACK);
    adb_close(fd);
    return rc;
}

bool read_input_file(const char* path, std::string* data) {
    if (!android::base::ReadFileToString(path, data, true)) {
        fprintf(stderr, "error: Failed to read content of '%s': %s\n", path, strerror(errno));
        return false;
    }
    return true;
}

// mldb tls-cert-add FILE: "tls_cert_addv2:" with the certificate as stdin.
int tls_cert_add_command(int argc, const char** argv) {
    if (!require_compat(2051)) return 1;
    if (argc != 2) {
        fprintf(stderr, argc < 2 ? "error: Missing required arguments\n"
                                 : "error: Unexpected argument '%s'\n", argv[argc - 1]);
        return 1;
    }
    std::string cert;
    if (!read_input_file(argv[1], &cert)) return 1;
    return run_service_with_stdin("tls_cert_addv2:", {cert});
}

// mldb provision install FILE | set-key KEY | show current|pending. Provisioning is handled by
// guardiand, so these go to the device's Guardian interface.
int provision_command(int argc, const char** argv) {
    if (argc < 2) {
        fprintf(stderr, "error: Missing arguments\n");
        return 1;
    }
    const std::string op = argv[1];
    if (op == "show") {
        if (argc != 3 || (strcmp(argv[2], "current") != 0 && strcmp(argv[2], "pending") != 0)) {
            fprintf(stderr, "error: usage: mldb provision show current|pending\n");
            return 1;
        }
        if (!select_guardian_transport()) return 1;
        return run_service(std::string("provision_show_") + argv[2] + "v2:", true);
    }
    if (op != "install" && op != "set-key") {
        fprintf(stderr, "error: Unrecognized operation '%s'\n", argv[1]);
        return 1;
    }
    if (argc < 3) {
        fprintf(stderr, "error: Missing arguments\n");
        return 1;
    }
    if (argc > 3) {
        fprintf(stderr, "error: Unexpected argument: '%s'\n", argv[3]);
        return 1;
    }
    if (op == "set-key") {
        if (!select_guardian_transport()) return 1;
        return run_service("provision_set_keyv2:" + escape_arg(argv[2]), true);
    }
    std::string profile;
    if (!read_input_file(argv[2], &profile)) return 1;
    if (profile.empty()) {
        fprintf(stderr, "error: Empty provisioning file %s\n", argv[2]);
        return 1;
    }
    if (!select_guardian_transport()) return 1;
    return run_service_with_stdin("provision_installv2:", {profile});
}

// mldb crashdump list [-j]               -> "bugreportzv2:-l[ -j]"
// mldb crashdump get [all|EXE|PID] [OUT]  -> "bugreportzv2:-g ID" (default "latest")
int crashdump_command(int argc, const char** argv) {
    if (!require_compat(2007)) return 1;
    if (argc < 2) {
        fprintf(stderr, "error: crashdump command not specified\n");
        return 1;
    }
    const std::string op = argv[1];
    if (op == "list") {
        bool json = false;
        for (int i = 2; i < argc; ++i) {
            if (strcmp(argv[i], "-j") != 0) {
                fprintf(stderr, "error: Unexpected argument '%s'\n", argv[i]);
                return 1;
            }
            json = true;
        }
        return run_service(std::string("bugreportzv2:-l") + (json ? " -j" : ""), true);
    }
    if (op != "get") {
        fprintf(stderr, "error: Operation not specified (list|get): '%s'\n", argv[1]);
        return 1;
    }
    if (argc > 4) {
        fprintf(stderr, "error: Unexpected argument '%s'\n", argv[4]);
        return 1;
    }
    const std::string id = argc >= 3 ? argv[2] : "latest";
    if (id.find_first_of(" \t\n\r") != std::string::npos) {
        fprintf(stderr, "error: Argument '%s' contains invalid characters\n", id.c_str());
        return 1;
    }
    const std::string service = "bugreportzv2:-g " + id;
    if (argc < 4) return run_service(service, true);

    std::string error;
    int fd = adb_connect(service, &error);
    if (fd < 0) {
        fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }
    std::string output;
    DefaultStandardStreamsCallback callback(&output, nullptr);
    int rc = read_and_dump(fd, true, &callback);
    adb_close(fd);
    if (!android::base::WriteStringToFile(output, argv[3])) {
        fprintf(stderr, "error: Failed to write to output file '%s'\n", argv[3]);
        return 1;
    }
    return rc;
}

// mldb wifi OPERATION [ARGS]: "wifiv2:" + escaped args; the device implements the operations
// (on, off, scan, status, configure, configure-ent, forget, renew, list, join; see wifi --help).
// For configure-ent, the files after --cert, --ca_cert and --privkey are replaced by "-" and sent
// as stdin, each preceded by "size=0x%08x"; a .p12/.pfx --cert adds --cert_is_pkcs12.
int wifi_command(int argc, const char** argv) {
    if (!require_compat(2014)) return 1;
    std::vector<std::string> args(argv + 1, argv + argc);
    std::vector<std::string> files;
    if (!args.empty() && args[0] == "configure-ent") {
        bool expect_file = false, is_cert = false, pkcs12 = false;
        for (std::string& a : args) {
            if (expect_file) {
                if (is_cert && (android::base::EndsWithIgnoreCase(a, ".pfx") ||
                                android::base::EndsWithIgnoreCase(a, ".p12"))) {
                    pkcs12 = true;
                }
                files.push_back(a);
                a = "-";
                expect_file = is_cert = false;
            } else if (a == "--cert") {
                expect_file = is_cert = true;
            } else if (a == "--ca_cert" || a == "--privkey") {
                expect_file = true;
            }
        }
        if (expect_file) {
            fprintf(stderr, "error: file not specified\n");
            return 1;
        }
        if (pkcs12) args.push_back("--cert_is_pkcs12");
    }
    const std::string service = "wifiv2:" + join_escaped(args);
    if (files.empty()) return run_service(service, true);

    std::vector<std::string> payload;
    for (const std::string& f : files) {
        std::string content;
        if (!android::base::ReadFileToString(f, &content, true)) {
            fprintf(stderr, "error: Failed to open %s: %s\n", f.c_str(), strerror(errno));
            return 1;
        }
        if (content.empty()) {
            fprintf(stderr, "error: Empty file %s\n", f.c_str());
            return 1;
        }
        payload.push_back(
                android::base::StringPrintf("size=0x%08x", static_cast<unsigned>(content.size())));
        payload.push_back(std::move(content));
    }
    return run_service_with_stdin(service, payload);
}

// Recognized by the Windows client but not yet reverse engineered for this port.
const char* const kUnported[] = {
    "attach", "bugreport",
    "rm", "cp", "mv", "mkdir", "setprop", "guardian-install", "guardian-uninstall", "guardian-start", "guardian-stop",
};

}  // namespace

bool mldb_dispatch(int argc, const char** argv, int* exit_code) {
    const std::string cmd = argv[0];

    for (const V2Command& c : kV2Commands) {
        if (cmd == c.name) {
            *exit_code = require_compat(c.min_compat)
                             ? run_service(c.service + join_escaped(argc - 1, argv + 1), true)
                             : 1;
            return true;
        }
    }

    if (cmd == "access-status" || cmd == "lock" || cmd == "unlock" || cmd == "changepin" ||
        cmd == "oobestatus" || cmd == "cloudlogin" || cmd == "setpin") {
        *exit_code = access_command(argc, argv);
    } else if (cmd == "ps") {
        *exit_code = list_command(argc, argv, "ps:", "psv2:", 1003);
    } else if (cmd == "packages") {
        *exit_code = list_command(argc, argv, "packages:", "packagesv2:", 2000);
    } else if (cmd == "mlma") {
        *exit_code = mlma_command(argc, argv);
    } else if (cmd == "uninstall") {
        *exit_code = uninstall_command(argc, argv);
    } else if (cmd == "getprop") {
        *exit_code = getprop_command(argc, argv);
    } else if (cmd == "provision") {
        *exit_code = provision_command(argc, argv);
    } else if (cmd == "tls-cert-add") {
        *exit_code = tls_cert_add_command(argc, argv);
    } else if (cmd == "wifi") {
        *exit_code = wifi_command(argc, argv);
    } else if (cmd == "crashdump") {
        *exit_code = crashdump_command(argc, argv);
    } else if (cmd == "shutdown") {
        *exit_code = run_service("reboot:shutdown", false);
    } else if (cmd == "log") {
        *exit_code = log_command(argc, argv);
    } else if (cmd == "launch") {
        *exit_code = launch_command(argc, argv);
    } else if (cmd == "terminate") {
        *exit_code = terminate_command(argc, argv);
    } else if (cmd == "capture") {
        *exit_code = capture_command(argc, argv);
    } else if (cmd == "install") {
        *exit_code = install_command(argc, argv);
    } else if (cmd == "push" || cmd == "pull" || cmd == "ls") {
        *exit_code = file_command(argc, argv);
    } else if (cmd == "guardian-version" || cmd == "guardian-running") {
        *exit_code = guardian_command(argc, argv);
    } else if (cmd == "guardian-compatver") {
        *exit_code = select_guardian_transport() ? run_service("compatver:", true) : 1;
    } else if (cmd == "compatver") {
        *exit_code = run_service("compatver:", true);
    } else if (cmd == "get-daemon-compat") {
        printf("%u\n", daemon_compat());
        *exit_code = 0;
    } else if (cmd == "get-client-compat") {
        printf("%u\n", kMldbClientCompat);
        *exit_code = 0;
    } else if (cmd == "raw-service") {
        *exit_code = raw_service_command(argc, argv);
    } else {
        for (const char* name : kUnported) {
            if (cmd == name) {
                fprintf(stderr,
                        "mldb: '%s' is not ported to Linux yet (try 'mldb raw-service').\n",
                        argv[0]);
                *exit_code = 1;
                return true;
            }
        }
        return false;
    }
    return true;
}

const char* const kMldbHelp =
    "Magic Leap Device Bridge (Linux port)\n"
    "\n"
    "global options:\n"
    " -d                       use the only connected USB device\n"
    " -s SERIAL                use the device with the given serial\n"
    " -H HOST / -P PORT        mldb server host/port (default localhost:5038;\n"
    "                          env MLDB_SERVER_HOST / MLDB_SERVER_PORT)\n"
    "\n"
    "server and connection:\n"
    " devices [-l] | connect HOST[:PORT] | disconnect [HOST[:PORT]]\n"
    " start-server | kill-server | wait-for-device | reconnect\n"
    " get-state | get-serialno | get-devpath | keygen FILE | version\n"
    " forward ... | reverse ...       (same syntax as adb)\n"
    " reboot [bootloader] | shutdown | usb | tcpip [-p] PORT\n"
    "\n"
    "device:\n"
    " ps [-j] | packages [-j] | uninstall PKG | getprop [NAME]\n"
    " get-name | get-standby | battery | df [--iec] | date [-u] [+FORMAT]\n"
    " top [...] | ifconfig [-a] [IFACE] | ping [-c N] HOST | ping-response on|off\n"
    " access-status | lock | unlock PIN | changepin OLD NEW\n"
    " controller ... | mlma ... | perf ... | notify ... | fsnotify ... | eula ...\n"
    " wifi on|off|status|list|scan|configure|configure-ent|forget|renew|join ...  (wifi --help)\n"
    " audiocapture ... | audioplayer ... | rtsp-token ... | reset-headpose\n"
    " tls-cert-list | tls-cert-add FILE | tls-cert-remove FINGERPRINT\n"
    " provision show current|pending | provision install FILE | provision set-key KEY\n"
    " crashdump list [-j] | crashdump get [all|EXE|PID] [OUTFILE]\n"
    "\n"
    "apps and files:\n"
    " install [-u] FILE.mpk\n"
    " launch [-f] [-i VALUE] [-w] [-x] [-v NAME=VALUE]... [--auto-net-privs] PKG [COMP]\n"
    " terminate [-f] PKG [COMP]\n"
    " log [-c] [-d] [-v FORMAT] [-t N] [-T N] [TAG[:PRIORITY]...]\n"
    "                          (env MLDB_LOG_FORMAT, MLDB_LOG_TAGS)\n"
    " capture image [-r] [-q 1080p|720p] [-b alpha|additive|hybrid] DEST.jpg\n"
    " capture video [-r] [-d] [-q ...] [-b ...] [-a virtual|mixed] (-f CNT | -t SEC | -w) DEST.mp4\n"
    " push <-p PKG | -D> LOCAL... REMOTE      (-D: documents directory; -p: debuggable apps)\n"
    " pull <-p PKG | -D> [-a] REMOTE [LOCAL]\n"
    " ls   <-p PKG | -D> PATH\n"
    "\n"
    "guardian (the device's Guardian USB interface, listed as SERIAL-guardian):\n"
    " guardian-version SENTINEL_ID | guardian-running SENTINEL_ID | guardian-compatver\n"
    "\n"
    "diagnostics:\n"
    " get-daemon-compat | get-client-compat | getcompat | compatver\n"
    " raw-service SERVICE [--shell-protocol]   open any device service and dump the reply\n"
    "\n"
    "not ported yet: launch -d/-p, attach, bugreport, rm/cp/mv/mkdir,\n"
    " guardian-install/uninstall/start/stop\n";
