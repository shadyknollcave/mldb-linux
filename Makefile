SRC      := .
OUT      := out
BIN      := $(OUT)/mldb
VERSION  := 0.98.30-linux

CXX      ?= g++
CC       ?= gcc

INCLUDES := -Istubs/include -I$(SRC)/adb -I$(SRC)/base/include -I$(SRC)/include \
            -I$(SRC)/libcutils/include -I$(SRC)/liblog/include \
            -I$(SRC)/libcrypto_utils/include

DEFS     := -DADB_HOST=1 -D_GNU_SOURCE -D_Nonnull= -D_Nullable= -DADB_VERSION='"$(VERSION)"' \
            -DOPENSSL_API_COMPAT=0x10100000L -DFAKE_LOG_DEVICE=1
WARN     := -Wall -Wno-unused-parameter -Wno-missing-field-initializers \
            -Wno-deprecated-declarations
CXXFLAGS ?= -O2 -g
CFLAGS   ?= -O2 -g
CXXFLAGS += -include cstring -std=gnu++17 $(WARN) $(DEFS) $(INCLUDES)
CFLAGS   += -std=gnu11 $(WARN) $(DEFS) $(INCLUDES)
LDLIBS   := -lcrypto -lpthread -lrt -ldl

ADB_SRCS := $(addprefix $(SRC)/adb/, \
    adb.cpp adb_io.cpp adb_listeners.cpp adb_trace.cpp adb_utils.cpp \
    fdevent.cpp sockets.cpp socket_spec.cpp sysdeps/errno.cpp \
    transport.cpp transport_local.cpp transport_usb.cpp \
    adb_auth_host.cpp transport_mdns_unsupported.cpp \
    sysdeps_unix.cpp sysdeps/posix/network.cpp \
    client/usb_dispatch.cpp client/usb_linux.cpp diagnose_usb.cpp \
    adb_client.cpp bugreport.cpp client/main.cpp console.cpp \
    commandline.cpp file_sync_client.cpp line_printer.cpp services.cpp \
    shell_service_protocol.cpp mldb_commands.cpp)

BASE_SRCS := $(addprefix $(SRC)/base/, \
    chrono_utils.cpp errors_unix.cpp file.cpp logging.cpp \
    parsenetaddress.cpp quick_exit.cpp stringprintf.cpp strings.cpp)

CUTILS_SRCS := $(addprefix $(SRC)/libcutils/, \
    socket_inaddr_any_server_unix.c socket_local_client_unix.c \
    socket_local_server_unix.c socket_network_client_unix.c \
    sockets_unix.cpp sockets.cpp android_get_control_file.cpp)

CRYPTO_SRCS := $(SRC)/libcrypto_utils/android_pubkey.c

STUB_SRCS := stubs/usb_libusb_stub.cpp

SRCS := $(ADB_SRCS) $(BASE_SRCS) $(CUTILS_SRCS) $(CRYPTO_SRCS) $(STUB_SRCS)
OBJS := $(patsubst %,$(OUT)/obj/%.o,$(SRCS))

all: $(BIN)

$(BIN): $(OBJS)
	$(CXX) -o $@ $^ $(LDLIBS)

$(OUT)/obj/%.cpp.o: %.cpp
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) -c $< -o $@

$(OUT)/obj/%.c.o: %.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

clean:
	rm -rf $(OUT)

.PHONY: all clean
