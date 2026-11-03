/*
 * Copyright 2026, UNSW
 * SPDX-License-Identifier: BSD-2-Clause
 */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>
#include <lions/firewall/ap_protocol.h>
#include "ap_radio.h"

#define HOSTAPD_CONFIG "/run/hostapd.conf"
#define HOSTAPD_CONTROL "/run/hostapd"
#define HOSTAPD_LOG "/run/hostapd.log"

static char interface[16] = "wlan0";
static char phy[16] = "phy0";
static pid_t hostapd_pid = -1;
static bool executor_failed;
static volatile sig_atomic_t exiting;
static int control_fd = -1;
static uint16_t last_error;
static uint64_t enabled_at;
static ap_capabilities_t capabilities;
static char command_output[65536];
static ap_decoder_t decoder;

static uint64_t milliseconds(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void pause_ms(unsigned ms)
{
    struct timespec interval = { .tv_sec = ms / 1000, .tv_nsec = (ms % 1000) * 1000000L };
    nanosleep(&interval, NULL);
}

static bool reap(pid_t pid, unsigned timeout)
{
    uint64_t deadline = milliseconds() + timeout;
    do {
        int status;
        pid_t result = waitpid(pid, &status, WNOHANG);
        if (result == pid || (result < 0 && errno == ECHILD)) {
            return true;
        }
        pause_ms(10);
    } while (milliseconds() < deadline);
    return false;
}

static bool terminate(pid_t pid)
{
    if (pid <= 1) {
        return true;
    }
    kill(pid, SIGTERM);
    if (reap(pid, 1000)) {
        return true;
    }
    kill(pid, SIGKILL);
    if (!reap(pid, 1000)) {
        executor_failed = true;
        return false;
    }
    return true;
}

// A stalled iw or ip command must not hold up the control connection.
static bool run(char *const argv[], char *output, size_t size, unsigned timeout)
{
    int descriptors[2];
    if (executor_failed || pipe(descriptors)) {
        return false;
    }
    pid_t pid = fork();
    if (pid == 0) {
        dup2(descriptors[1], STDOUT_FILENO);
        int null = open("/dev/null", O_RDWR | O_CLOEXEC);
        if (null >= 0) {
            dup2(null, STDERR_FILENO);
            dup2(null, STDIN_FILENO);
        }
        close(descriptors[0]);
        close(descriptors[1]);
        execv(argv[0], argv);
        _exit(127);
    }
    close(descriptors[1]);
    if (pid < 0) {
        close(descriptors[0]);
        return false;
    }
    fcntl(descriptors[0], F_SETFL, O_NONBLOCK);
    size_t length = 0;
    bool overflow = false;
    uint64_t deadline = milliseconds() + timeout;
    int status = 0;
    bool done = false;
    while (milliseconds() < deadline && !exiting) {
        char bytes[2048];
        ssize_t received = read(descriptors[0], bytes, sizeof(bytes));
        if (received > 0) {
            size_t available = output && size ? size - 1 - length : 0;
            size_t copied = (size_t)received < available ? (size_t)received : available;
            if (copied) {
                memcpy(output + length, bytes, copied);
                length += copied;
            }
            if (output && copied < (size_t)received) {
                overflow = true;
            }
            continue;
        }
        if (received == 0) {
            if (waitpid(pid, &status, WNOHANG) == pid) {
                done = true;
                break;
            }
            pause_ms(10);
        } else {
            struct pollfd fd = { .fd = descriptors[0], .events = POLLIN };
            poll(&fd, 1, 10);
        }
    }
    close(descriptors[0]);
    if (output && size) {
        output[length] = 0;
    }
    if (!done) {
        (void)terminate(pid);
        return false;
    }
    return !overflow && WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

static bool hostapd_request(const char *command, char *output, size_t size)
{
    int fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (fd < 0) {
        return false;
    }
    struct sockaddr_un local = { .sun_family = AF_UNIX };
    struct sockaddr_un remote = { .sun_family = AF_UNIX };
    snprintf(local.sun_path, sizeof(local.sun_path), "/run/ap-control-%ld", (long)getpid());
    snprintf(remote.sun_path, sizeof(remote.sun_path), HOSTAPD_CONTROL "/%s", interface);
    unlink(local.sun_path);
    bool ok = bind(fd, (struct sockaddr *)&local, sizeof(local)) == 0
           && connect(fd, (struct sockaddr *)&remote, sizeof(remote)) == 0
           && send(fd, command, strlen(command), 0) == (ssize_t)strlen(command);
    if (ok) {
        struct pollfd poll_fd = { .fd = fd, .events = POLLIN };
        ok = poll(&poll_fd, 1, 200) > 0;
    }
    if (ok) {
        ssize_t n = recv(fd, output, size - 1, MSG_TRUNC);
        ok = n >= 0 && (size_t)n < size;
        if (ok) {
            output[n] = 0;
        }
    }
    close(fd);
    unlink(local.sun_path);
    return ok;
}

static void render_hostapd_config(FILE *file, const ap_config_t *config, const ap_radio_option_t *option)
{
    const ap_settings_t *settings = &config->settings;
    fprintf(file,
            "driver=nl80211\ninterface=%s\nbridge=br-wifi\n"
            "ctrl_interface=" HOSTAPD_CONTROL "\n"
            "logger_syslog=0\nlogger_stdout=0\ncountry_code=%c%c\n"
            "ieee80211d=1\nssid2=",
            interface, settings->country[0], settings->country[1]);
    for (uint8_t i = 0; i < settings->ssid_len; i++) {
        fprintf(file, "%02x", settings->ssid[i]);
    }
    fprintf(file,
            "\nhw_mode=%c\nchannel=%u\nmax_num_sta=%u\n"
            "beacon_int=100\ndtim_period=2\nwmm_enabled=1\n"
            "ieee80211n=1\nieee80211ax=1\n"
            "wpa=2\nrsn_pairwise=CCMP\nwpa_key_mgmt=WPA-PSK SAE\n"
            "ieee80211w=1\nsae_require_mfp=1\nwpa_passphrase=%.*s\n",
            settings->band == AP_BAND_2GHZ ? 'g' : 'a', settings->channel, AP_MAX_STATIONS, config->passphrase_len,
            config->passphrase);
    if (settings->width >= AP_WIDTH_40) {
        // Each HT40 pair has the secondary channel above its lower primary.
        int lowest = option->center_channel - (settings->width == AP_WIDTH_80 ? 6 : 2);
        fprintf(file, "ht_capab=[HT40%c]\n", (settings->channel - lowest) % 8 == 0 ? '+' : '-');
    }
    if (settings->band == AP_BAND_5GHZ) {
        fprintf(file, "ieee80211ac=1\n");
    }
    if (settings->width == AP_WIDTH_80) {
        fprintf(file,
                "vht_oper_chwidth=1\nvht_oper_centr_freq_seg0_idx=%u\n"
                "he_oper_chwidth=1\nhe_oper_centr_freq_seg0_idx=%u\n",
                option->center_channel, option->center_channel);
    }
}

static bool write_hostapd_config(const ap_config_t *config)
{
    const ap_radio_option_t *option = ap_find_option(&capabilities, &config->settings);
    if (!option) {
        return false;
    }
    FILE *file = fopen(HOSTAPD_CONFIG, "w");
    if (!file) {
        return false;
    }
    render_hostapd_config(file, config, option);
    bool ok = !ferror(file);
    return fclose(file) == 0 && ok;
}

static bool read_country(uint8_t country[2])
{
    char *args[] = { "/usr/sbin/iw", "phy", phy, "reg", "get", NULL };
    if (!run(args, command_output, sizeof(command_output), 300)) {
        return false;
    }
    const char *entry = strstr(command_output, "country ");
    if (!entry || strlen(entry) < 11 || entry[10] != ':' || strstr(entry + 11, "country ")) {
        return false;
    }
    memcpy(country, entry + 8, 2);
    return true;
}

static bool get_capabilities(const uint8_t country[2], ap_capabilities_t *caps)
{
    if (country[0] < 'A' || country[0] > 'Z' || country[1] < 'A' || country[1] > 'Z') {
        return false;
    }
    char code[3] = { country[0], country[1], 0 };
    char *set[] = { "/usr/sbin/iw", "reg", "set", code, NULL };
    if (!run(set, NULL, 0, 500)) {
        return false;
    }
    uint8_t active_country[2];
    char channels[16384];
    char *channel_args[] = { "/usr/sbin/iw", "phy", phy, "channels", NULL };
    char *info[] = { "/usr/sbin/iw", "phy", phy, "info", NULL };
    // The driver may still be using the previous country after iw reg set returns.
    uint64_t deadline = milliseconds() + 1000;
    do {
        if (read_country(active_country) && !memcmp(active_country, country, 2)) {
            return run(channel_args, channels, sizeof(channels), 500)
                && run(info, command_output, sizeof(command_output), 500)
                && ap_radio_options(caps, country, channels, command_output);
        }
        pause_ms(50);
    } while (milliseconds() < deadline && !exiting);
    return false;
}

static bool parse_mac(const char *text, uint8_t mac[6])
{
    return sscanf(text, "%2hhx:%2hhx:%2hhx:%2hhx:%2hhx:%2hhx",
                  &mac[0], &mac[1], &mac[2], &mac[3], &mac[4], &mac[5]) == 6;
}

static void status_line(ap_status_t *status, char *line)
{
    char *value = strchr(line, '=');
    if (!value) {
        return;
    }
    *value++ = 0;
    if (!strcmp(line, "state")) {
        if (!strcmp(value, "ENABLED")) {
            status->state = AP_STATE_ENABLED;
        } else if (!strcmp(value, "DISABLED")) {
            status->state = AP_STATE_DOWN;
        } else {
            status->state = AP_STATE_STARTING;
        }
    } else if (!strcmp(line, "bssid[0]")) {
        if (parse_mac(value, status->bssid)) {
            status->flags |= AP_STATUS_IDENTITY_VALID;
        }
    } else if (!strcmp(line, "ssid[0]")) {
        // hostapd escapes quotes and backslashes in the SSID.
        size_t n = 0;
        while (*value && n < AP_SSID_MAX_LEN) {
            if (*value == '\\') {
                value++;
                if (*value != '\\' && *value != '"') {
                    status->ssid_len = 0;
                    return;
                }
            }
            status->ssid[n++] = *value++;
        }
        status->ssid_len = *value ? 0 : n;
    }
}

static bool radio_line(ap_status_t *status, const char *line)
{
    unsigned channel, mhz, width, center;
    const char *center_field = strstr(line, ", center1:");
    if (!center_field || sscanf(line, " channel %u (%u MHz), width: %u MHz", &channel, &mhz, &width) != 3
        || sscanf(center_field, ", center1: %u MHz", &center) != 1 || channel > UINT8_MAX || mhz > UINT16_MAX
        || (width != 20 && width != 40 && width != 80)) {
        return false;
    }
    ap_settings_t observed = {
        .band = mhz < 3000 ? AP_BAND_2GHZ : AP_BAND_5GHZ,
        .channel = channel,
        .width = width == 20 ? AP_WIDTH_20 : width == 40 ? AP_WIDTH_40 : AP_WIDTH_80,
    };
    const ap_radio_option_t *option = ap_find_option(&capabilities, &observed);
    unsigned base_mhz = observed.band == AP_BAND_2GHZ ? 2407 : 5000;
    if (!option || center != base_mhz + 5U * option->center_channel || mhz != base_mhz + 5U * channel) {
        return false;
    }
    status->channel = channel;
    status->freq_mhz = mhz;
    status->band = observed.band;
    status->width = observed.width;
    return true;
}

static bool get_status(ap_status_t *status)
{
    memset(status, 0, sizeof(*status));
    status->last_error_code = last_error;
    if (hostapd_pid < 0) {
        status->state = last_error == AP_RESULT_OK ? AP_STATE_DOWN : AP_STATE_FAILED;
        return true;
    }
    if (waitpid(hostapd_pid, NULL, WNOHANG) == hostapd_pid) {
        hostapd_pid = -1;
        last_error = AP_RESULT_HOSTAPD_FAILED;
        status->last_error_code = last_error;
        status->state = AP_STATE_FAILED;
        return true;
    }
    if (!hostapd_request("STATUS", command_output, sizeof(command_output))) {
        status->state = AP_STATE_FAILED;
        return false;
    }
    char *save;
    for (char *line = strtok_r(command_output, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        status_line(status, line);
    }
    char *info[] = { "/usr/sbin/iw", "dev", interface, "info", NULL };
    if (!run(info, command_output, sizeof(command_output), 400)) {
        return false;
    }
    for (char *line = strtok_r(command_output, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (radio_line(status, line)) {
            status->ap_uptime_s = (milliseconds() - enabled_at) / 1000;
            return read_country(status->country);
        }
    }
    return false;
}

static bool stop_hostapd(void)
{
    bool ok = terminate(hostapd_pid);
    if (ok) {
        hostapd_pid = -1;
    }
    char path[108];
    snprintf(path, sizeof(path), HOSTAPD_CONTROL "/%s", interface);
    unlink(path);
    unlink(HOSTAPD_CONFIG);
    char *down[] = { "/sbin/ip", "link", "set", "dev", interface, "down", NULL };
    char *detach[] = { "/sbin/ip", "link", "set", "dev", interface, "nomaster", NULL };
    return run(down, NULL, 0, 500) && run(detach, NULL, 0, 500) && ok;
}

static uint16_t disable_ap(void)
{
    last_error = stop_hostapd() ? AP_RESULT_OK : AP_RESULT_HOSTAPD_FAILED;
    return last_error;
}

static uint16_t apply_config(const ap_config_t *config, ap_status_t *status)
{
    if (!config->settings.radio_enabled || !ap_validate_config(config, NULL)) {
        return AP_RESULT_INVALID_CONFIG;
    }
    if (executor_failed) {
        return AP_RESULT_UNAVAILABLE;
    }
    // Refresh the driver's regulatory limits before writing the new channel.
    bool ok = stop_hostapd() && get_capabilities(config->settings.country, &capabilities)
           && write_hostapd_config(config);
    if (ok) {
        hostapd_pid = fork();
        if (hostapd_pid == 0) {
            int log = open(HOSTAPD_LOG, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            if (log >= 0) {
                dup2(log, STDOUT_FILENO);
                dup2(log, STDERR_FILENO);
                close(log);
            }
            execl("/usr/sbin/hostapd", "hostapd", HOSTAPD_CONFIG, (char *)NULL);
            _exit(127);
        }
        ok = hostapd_pid > 1;
    }
    if (ok) {
        enabled_at = milliseconds();
        uint64_t deadline = milliseconds() + 30000;
        ok = false;
        do {
            if (get_status(status) && status->state == AP_STATE_ENABLED
                && ap_status_matches(status, config, &capabilities)) {
                ok = true;
                break;
            }
            if (hostapd_pid < 0) {
                break;
            }
            pause_ms(100);
        } while (milliseconds() < deadline && !exiting);
    }
    if (!ok) {
        (void)stop_hostapd();
        last_error = AP_RESULT_HOSTAPD_FAILED;
        memset(status, 0, sizeof(*status));
        status->state = AP_STATE_FAILED;
        status->last_error_code = last_error;
        return AP_RESULT_HOSTAPD_FAILED;
    }
    last_error = AP_RESULT_OK;
    status->last_error_code = last_error;
    return AP_RESULT_OK;
}

static bool get_stations(ap_state_response_t *state)
{
    char *args[] = { "/usr/sbin/iw", "dev", interface, "station", "dump", NULL };
    if (!run(args, command_output, sizeof(command_output), 400)) {
        return false;
    }
    char *save;
    ap_station_t *station = NULL;
    for (char *line = strtok_r(command_output, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        if (!strncmp(line, "Station ", 8)) {
            state->status.station_count++;
            station = state->station_valid < AP_MAX_STATIONS ? &state->stations[state->station_valid++] : NULL;
            if (station && !parse_mac(line + 8, station->mac)) {
                return false;
            }
        } else if (station) {
            unsigned long long wide;
            int signed_value;
            if (sscanf(line, " rx bytes: %llu", &wide) == 1) {
                station->rx_bytes = wide;
                station->flags |= AP_STATION_RX_BYTES_VALID;
            } else if (sscanf(line, " tx bytes: %llu", &wide) == 1) {
                station->tx_bytes = wide;
                station->flags |= AP_STATION_TX_BYTES_VALID;
            } else if (sscanf(line, " signal: %d", &signed_value) == 1 && signed_value >= -127 && signed_value <= 0) {
                station->signal_dbm = signed_value;
                station->flags |= AP_STATION_SIGNAL_VALID;
            }
        }
    }
    if (state->status.station_count > state->station_valid) {
        state->status.flags |= AP_STATUS_TRUNCATED;
    }
    return true;
}

static void get_state(ap_state_response_t *state)
{
    memset(state, 0, sizeof(*state));
    if (!get_status(&state->status)) {
        state->result = AP_RESULT_UNAVAILABLE;
        return;
    }
    if (state->status.state == AP_STATE_ENABLED) {
        if (!get_stations(state)) {
            state->result = AP_RESULT_UNAVAILABLE;
            state->station_valid = 0;
            state->status.station_count = 0;
        }
    }
}

static bool write_reply(const ap_message_t *reply)
{
    uint8_t frame[AP_FRAME_SIZE];
    size_t length = ap_encode(reply, frame);
    size_t offset = 0;
    uint64_t deadline = milliseconds() + 2000;
    while (offset < length && milliseconds() < deadline && !exiting) {
        ssize_t count = write(control_fd, frame + offset, length - offset);
        if (count > 0) {
            offset += count;
        } else if (count < 0 && errno != EINTR && errno != EAGAIN) {
            return false;
        } else {
            struct pollfd fd = { .fd = control_fd, .events = POLLOUT };
            poll(&fd, 1, 100);
        }
    }
    return offset == length;
}

static bool handle_request(const ap_message_t *message)
{
    ap_message_t reply = { .type = message->type | AP_REPLY };
    switch (message->type) {
    case AP_MSG_GET_CAPABILITIES:
        if (get_capabilities(message->data.country, &capabilities)) {
            reply.data.discovery.capabilities = capabilities;
        } else {
            reply.data.discovery.result = AP_RESULT_UNAVAILABLE;
        }
        break;
    case AP_MSG_APPLY_CONFIG:
        reply.data.apply.result = apply_config(&message->data.config, &reply.data.apply.status);
        break;
    case AP_MSG_STOP:
        reply.data.result = disable_ap();
        break;
    case AP_MSG_GET_STATE:
        get_state(&reply.data.state);
        break;
    case AP_MSG_PING:
        break;
    default:
        return true;
    }
    return write_reply(&reply);
}

static void signal_exit(int signal)
{
    (void)signal;
    exiting = 1;
}

int main(int argc, char **argv)
{
    if (argc != 3 || strlen(argv[1]) >= sizeof(interface) || strlen(argv[2]) >= sizeof(phy)) {
        return EXIT_FAILURE;
    }
    strcpy(interface, argv[1]);
    strcpy(phy, argv[2]);
    umask(077);
    signal(SIGTERM, signal_exit);
    signal(SIGINT, signal_exit);
    signal(SIGPIPE, SIG_IGN);
    control_fd = open("/dev/hvc0", O_RDWR | O_CLOEXEC | O_NONBLOCK);
    if (control_fd < 0) {
        return EXIT_FAILURE;
    }
    struct termios attributes;
    if (tcgetattr(control_fd, &attributes)) {
        return EXIT_FAILURE;
    }
    cfmakeraw(&attributes);
    if (tcsetattr(control_fd, TCSANOW, &attributes)) {
        return EXIT_FAILURE;
    }
    bool ok = true;
    while (!exiting && ok) {
        struct pollfd fd = { .fd = control_fd, .events = POLLIN };
        if (poll(&fd, 1, 100) <= 0) {
            continue;
        }
        uint8_t bytes[512];
        ssize_t length = read(control_fd, bytes, sizeof(bytes));
        if (length < 0 && (errno == EINTR || errno == EAGAIN)) {
            continue;
        }
        if (length <= 0) {
            break;
        }
        for (ssize_t i = 0; i < length && ok; i++) {
            ap_message_t message;
            if (ap_decode(&decoder, bytes[i], &message)) {
                ok = handle_request(&message);
            }
        }
    }
    (void)stop_hostapd();
    close(control_fd);
    return EXIT_FAILURE;
}
