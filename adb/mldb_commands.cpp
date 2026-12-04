#include "mldb_commands.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <string>

#include <android-base/parseint.h>
#include <android-base/strings.h>

#include "adb_client.h"
#include "adb_io.h"
#include "adb_utils.h"
#include "commandline.h"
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

// Recognized by the Windows client but not yet reverse engineered for this port.
const char* const kUnported[] = {
    "install", "launch", "terminate", "log", "capture", "attach", "bugreport", "wifi",
    "provision", "tls-cert-add", "crashdump", "push", "pull", "ls", "rm", "cp", "mv", "mkdir",
    "setprop", "guardian-install", "guardian-uninstall", "guardian-start", "guardian-stop",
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
    } else if (cmd == "provision" && argc == 3 && !strcmp(argv[1], "show") &&
               (!strcmp(argv[2], "current") || !strcmp(argv[2], "pending"))) {
        *exit_code = run_service(std::string("provision_show_") + argv[2] + "v2:", true);
    } else if (cmd == "shutdown") {
        *exit_code = run_service("reboot:shutdown", false);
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
    " audiocapture ... | audioplayer ... | rtsp-token ... | reset-headpose\n"
    " tls-cert-list | tls-cert-remove FINGERPRINT\n"
    " provision show current|pending\n"
    "\n"
    "guardian (the device's Guardian USB interface, listed as SERIAL-guardian):\n"
    " guardian-version SENTINEL_ID | guardian-running SENTINEL_ID | guardian-compatver\n"
    "\n"
    "diagnostics:\n"
    " get-daemon-compat | get-client-compat | getcompat | compatver\n"
    " raw-service SERVICE [--shell-protocol]   open any device service and dump the reply\n"
    "\n"
    "not ported yet: install, launch, terminate, log, capture, attach, bugreport,\n"
    " wifi, provision install/set-key, tls-cert-add, crashdump, push/pull/ls/rm/cp/mv/mkdir,\n"
    " guardian-install/uninstall/start/stop\n";
