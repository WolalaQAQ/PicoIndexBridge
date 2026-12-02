// PicoIndexBridge root companion daemon (Android ARM64).
//
// Listens strictly on loopback UDP 127.0.0.1:29756 for authenticated commands
// from libpib_hook.so inside com.pico.xr.openxr_runtime:
//   - SUPPRESS <token> <lease_ms> : samples the live state and pauses running hand tracking
//   - RESTORE  <token>            : restores only the running session PIB paused
//   - PING     <token>            : liveness check
//
// Fail-safe: if lease expires (default max 3000 ms) or daemon receives SIGTERM/SIGINT,
// hand tracking is automatically restored to the saved baseline.
#define _GNU_SOURCE
#include <android/log.h>
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PIB_TOKEN_FILE    "/data/adb/pico_index_bridge/token.txt"
#define PIB_DEFAULT_PORT  29756
#define PIB_MAX_LEASE_MS  3000u
#define PIB_SETTLE_US     200000u
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, "pib-companion", __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, "pib-companion", __VA_ARGS__)

// Firmware 5.13.7: dumpsys reports the service's transition state, not the
// ConfigManager setting returned by TrackingControl query.
enum { HAND_UNKNOWN = -1, HAND_STARTING = 0, HAND_STARTED, HAND_STOPPING, HAND_STOPPED };

static volatile sig_atomic_t g_stop = 0;
static char g_token[96] = {0};
static char g_jar_path[512] = {0};
static bool g_stop_submitted = false;
static uint64_t g_lease_deadline_ms = 0;

static void on_sig(int sig) {
    (void)sig;
    g_stop = 1;
}

static uint64_t now_ms(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_BOOTTIME, &ts) != 0) return 0;
    return (uint64_t)ts.tv_sec * 1000ull + (uint64_t)ts.tv_nsec / 1000000ull;
}

static bool consttime_streq(const char* a, const char* b) {
    size_t la = strlen(a), lb = strlen(b);
    if (la != lb || la == 0) return false;
    unsigned char diff = 0;
    for (size_t i = 0; i < la; ++i) diff |= (unsigned char)(a[i] ^ b[i]);
    return diff == 0;
}

static void trim_str(char* s) {
    size_t n = strlen(s);
    while (n > 0 && (s[n - 1] == '\n' || s[n - 1] == '\r' || s[n - 1] == ' ' || s[n - 1] == '\t')) {
        s[--n] = '\0';
    }
}

static bool read_small_file(const char* path, char* out, size_t cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return false;
    ssize_t n = read(fd, out, cap - 1);
    close(fd);
    if (n <= 0) return false;
    out[n] = '\0';
    trim_str(out);
    return true;
}

static bool helper_line(char* const argv[], const char* jar, const char* prefix, char* out, size_t cap) {
    out[0] = '\0';
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0) return false;
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return false;
    }
    if (pid == 0) {
        dup2(pipefd[1], STDOUT_FILENO);
        close(pipefd[0]);
        close(pipefd[1]);
        int devnull = open("/dev/null", O_WRONLY);
        if (devnull >= 0) {
            dup2(devnull, STDERR_FILENO);
            close(devnull);
        }
        if (jar) setenv("CLASSPATH", jar, 1);
        execv(argv[0], argv);
        _exit(127);
    }
    close(pipefd[1]);
    FILE* stream = fdopen(pipefd[0], "r");
    if (stream) {
        char line[512];
        const size_t len = strlen(prefix);
        while (fgets(line, sizeof(line), stream)) {
            if (strncmp(line, prefix, len) != 0) continue;
            trim_str(line);
            if (strlen(line) < cap) memcpy(out, line, strlen(line) + 1);
        }
        fclose(stream);
    } else close(pipefd[0]);
    int status;
    pid_t waited;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    return waited == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0 && out[0];
}

static bool control(const char* op, char out[64]) {
    if (!g_jar_path[0] || access(g_jar_path, R_OK) != 0) return false;
    char* argv[] = {"/system/bin/toybox", "timeout", "-s", "KILL", "2", "/system/bin/app_process",
                    "/system/bin", "org.pib.TrackingControl", (char*)op, NULL};
    return helper_line(argv, g_jar_path, strcmp(op, "query") == 0 ? "tracking_config=" : "ok", out, 64);
}

static int tracking_enabled(void) {
    char reply[64];
    if (!control("query", reply)) return -1;
    if (!strcmp(reply, "tracking_config=1")) return 1;
    if (!strcmp(reply, "tracking_config=0")) return 0;
    return -1;
}

static int tracking_state(void) {
    char* argv[] = {"/system/bin/dumpsys", "-t", "1", "pvrtracking", NULL};
    char line[64];
    const char prefix[] = "hand tracking state ";
    if (!helper_line(argv, NULL, prefix, line, sizeof(line))) return HAND_UNKNOWN;
    const char* state = line + sizeof(prefix) - 1;
    return state[0] >= '0' && state[0] <= '3' && !state[1] ? state[0] - '0' : HAND_UNKNOWN;
}

static bool g_stop_confirmed = false;
static uint64_t g_last_recheck_ms = 0;

static bool apply_suppress(uint32_t lease_ms) {
    if (lease_ms < 500u) lease_ms = 500u;
    if (lease_ms > PIB_MAX_LEASE_MS) lease_ms = PIB_MAX_LEASE_MS;
    const uint64_t now = now_ms();
    const bool renewing = g_lease_deadline_ms != 0;
    g_lease_deadline_ms = now + lease_ms;
    if (renewing) {
        if (g_stop_confirmed || now - g_last_recheck_ms < 2500u) return true;
    }
    g_last_recheck_ms = now;
    const int enabled = tracking_enabled();
    const int state = tracking_state();
    if (!renewing) LOGI("SUPPRESS live baseline: enabled=%d state=%d", enabled, state);
    if (enabled == 0 || (enabled == 1 && state == HAND_STOPPED)) {
        if (g_stop_submitted && state == HAND_STOPPED) g_stop_confirmed = true;
        return true;
    }
    char reply[64];
    if (enabled != 1 || state != HAND_STARTED || !control("stop", reply)) {
        if (!renewing) g_lease_deadline_ms = 0;
        LOGW("SUPPRESS not applied");
        return false;
    }
    // If stop was delivered but its outcome isn't visible yet, still check
    // before releasing. A delivery acknowledgement alone does not own a pause.
    g_stop_submitted = true;
    usleep(PIB_SETTLE_US);
    const int stopped = tracking_state();
    LOGI("SUPPRESS stop readback: state=%d", stopped);
    g_stop_confirmed = (stopped == HAND_STOPPED);
    return g_stop_confirmed;
}

static bool apply_restore(const char* reason) {
    const bool had_session = g_lease_deadline_ms != 0;
    g_lease_deadline_ms = 0;
    g_stop_confirmed = false;
    if (!g_stop_submitted) {
        if (had_session) LOGI("RESTORE %s: no PIB pause", reason);
        return true;
    }
    LOGI("RESTORE %s: checking PIB pause", reason);
    int state = tracking_state();
    if (state == HAND_STARTING || state == HAND_STOPPING) {
        usleep(PIB_SETTLE_US);
        state = tracking_state();
    }
    if (state == HAND_STARTED) {
        g_stop_submitted = false;
        LOGI("RESTORE %s: already running", reason);
        return true;
    }
    if (state != HAND_STOPPED) {
        LOGW("RESTORE %s: cannot confirm PIB pause (state=%d)", reason, state);
        return false;
    }
    for (int attempt = 1; attempt <= 2; ++attempt) {
        // A confirmed external OFF wins over the old baseline.
        const int enabled = tracking_enabled();
        if (enabled != 1) {
            if (enabled == 0) g_stop_submitted = false;
            LOGI("RESTORE %s: current enabled=%d, no start", reason, enabled);
            return enabled == 0;
        }
        char reply[64];
        const bool submitted = control("start", reply);
        usleep(PIB_SETTLE_US);
        state = tracking_state();
        LOGI("RESTORE %s: attempt=%d submitted=%d state=%d", reason, attempt, submitted, state);
        if (state == HAND_STARTED) {
            g_stop_submitted = false;
            return true;
        }
    }
    LOGW("RESTORE %s: start not confirmed", reason);
    return false;
}

int main(int argc, char** argv) {
    uint16_t port = PIB_DEFAULT_PORT;
    for (int i = 1; i + 1 < argc; i += 2) {
        if (strcmp(argv[i], "--jar") == 0) {
            snprintf(g_jar_path, sizeof(g_jar_path), "%s", argv[i + 1]);
        } else if (strcmp(argv[i], "--token-file") == 0) {
            (void)read_small_file(argv[i + 1], g_token, sizeof(g_token));
        } else if (strcmp(argv[i], "--port") == 0) {
            long p = strtol(argv[i + 1], NULL, 10);
            if (p >= 1024 && p <= 65535) port = (uint16_t)p;
        }
    }
    if (!g_token[0]) {
        (void)read_small_file(PIB_TOKEN_FILE, g_token, sizeof(g_token));
    }
    if (!g_token[0]) {
        fprintf(stderr, "pib_companion: missing token\n");
        return 2;
    }

    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);

    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
    if (fd < 0) return 1;
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) != 0) {
        close(fd);
        return 1;
    }

    while (!g_stop) {
        struct pollfd pfd = {.fd = fd, .events = POLLIN, .revents = 0};
        int rc = poll(&pfd, 1, 200);
        if (g_lease_deadline_ms && now_ms() >= g_lease_deadline_ms) apply_restore("timeout");
        if (rc > 0 && (pfd.revents & POLLIN)) {
            char buf[256];
            struct sockaddr_in peer;
            socklen_t plen = sizeof(peer);
            ssize_t n = recvfrom(fd, buf, sizeof(buf) - 1, 0, (struct sockaddr*)&peer, &plen);
            if (n > 0) {
                buf[n] = '\0';
                trim_str(buf);
                char cmd[32] = {0}, tok[96] = {0};
                unsigned long lease = 2000;
                int fields = sscanf(buf, "%31s %95s %lu", cmd, tok, &lease);
                if (fields >= 2 && consttime_streq(tok, g_token)) {
                    const char* reply = "ERR\n";
                    if (strcmp(cmd, "SUPPRESS") == 0) {
                        if (apply_suppress((uint32_t)lease)) reply = "OK SUPPRESSED\n";
                    } else if (strcmp(cmd, "RESTORE") == 0) {
                        if (apply_restore("request")) reply = "OK RESTORED\n";
                    } else if (strcmp(cmd, "PING") == 0) {
                        reply = "OK PONG\n";
                    }
                    (void)sendto(fd, reply, strlen(reply), 0, (struct sockaddr*)&peer, plen);
                }
            }
        }
    }

    apply_restore("shutdown");
    close(fd);
    return 0;
}
