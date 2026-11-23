// PicoIndexBridge root companion daemon (Android ARM64).
//
// Listens strictly on loopback UDP 127.0.0.1:29756 for authenticated commands
// from libpib_hook.so inside com.pico.xr.openxr_runtime:
//   - SUPPRESS <token> <lease_ms> : saves pvrtracking baseline and pauses hand tracking
//   - RESTORE  <token>            : immediately restores hand tracking if baseline was enabled
//   - PING     <token>            : liveness check
//
// Fail-safe: if lease expires (default max 3000 ms) or daemon receives SIGTERM/SIGINT,
// hand tracking is automatically restored to the saved baseline.
#define _GNU_SOURCE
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
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define PIB_STATE_DIR     "/data/adb/pico_index_bridge"
#define PIB_BASELINE_FILE "/data/adb/pico_index_bridge/hand_baseline.txt"
#define PIB_TOKEN_FILE    "/data/adb/pico_index_bridge/token.txt"
#define PIB_DEFAULT_PORT  29756
#define PIB_MAX_LEASE_MS  3000u

static volatile sig_atomic_t g_stop = 0;
static char g_token[96] = {0};
static char g_jar_path[512] = {0};
static int g_baseline = -1; // -1=unknown, 0=disabled, 1=enabled
static bool g_suppressed = false;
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

static void save_baseline_file(int val) {
    mkdir(PIB_STATE_DIR, 0700);
    int fd = open(PIB_BASELINE_FILE, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return;
    char buf[8];
    int n = snprintf(buf, sizeof(buf), "%d\n", val);
    if (n > 0) (void)write(fd, buf, (size_t)n);
    fsync(fd);
    close(fd);
}

static int run_tracking_control(const char* op, char* out_buf, size_t out_cap) {
    if (!g_jar_path[0] || access(g_jar_path, R_OK) != 0) return -1;
    int pipefd[2];
    if (pipe2(pipefd, O_CLOEXEC) != 0) return -1;
    pid_t pid = fork();
    if (pid < 0) {
        close(pipefd[0]);
        close(pipefd[1]);
        return -1;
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
        setenv("CLASSPATH", g_jar_path, 1);
        char* argv[] = {"/system/bin/app_process", "/system/bin", "org.pib.TrackingControl", (char*)op, NULL};
        execv(argv[0], argv);
        _exit(127);
    }
    close(pipefd[1]);
    size_t used = 0;
    if (out_buf && out_cap > 0) {
        while (used + 1 < out_cap) {
            ssize_t r = read(pipefd[0], out_buf + used, out_cap - 1 - used);
            if (r < 0 && errno == EINTR) continue;
            if (r <= 0) break;
            used += (size_t)r;
        }
        out_buf[used] = '\0';
        trim_str(out_buf);
    }
    close(pipefd[0]);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    return (WIFEXITED(status) && WEXITSTATUS(status) == 0) ? 0 : -1;
}

static void ensure_baseline_known(void) {
    if (g_baseline >= 0) return;
    char buf[64] = {0};
    if (read_small_file(PIB_BASELINE_FILE, buf, sizeof(buf))) {
        if (buf[0] == '0' || buf[0] == '1') {
            g_baseline = buf[0] - '0';
            return;
        }
    }
    if (run_tracking_control("query", buf, sizeof(buf)) == 0) {
        if (strcmp(buf, "tracking_config=1") == 0) {
            g_baseline = 1;
            save_baseline_file(1);
        } else if (strcmp(buf, "tracking_config=0") == 0) {
            g_baseline = 0;
            save_baseline_file(0);
        }
    }
}

static void apply_suppress(uint32_t lease_ms) {
    if (lease_ms < 500u) lease_ms = 500u;
    if (lease_ms > PIB_MAX_LEASE_MS) lease_ms = PIB_MAX_LEASE_MS;
    g_lease_deadline_ms = now_ms() + lease_ms;
    if (g_suppressed) return;
    ensure_baseline_known();
    if (g_baseline == 1) {
        char resp[64] = {0};
        if (run_tracking_control("stop", resp, sizeof(resp)) == 0) {
            g_suppressed = true;
        }
    } else {
        g_suppressed = true;
    }
}

static void apply_restore(void) {
    g_lease_deadline_ms = 0;
    if (!g_suppressed) return;
    g_suppressed = false;
    if (g_baseline == 1) {
        char resp[64] = {0};
        (void)run_tracking_control("start", resp, sizeof(resp));
    }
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

    // Recover from a previous crash where hand tracking might have been left stopped.
    char saved[16] = {0};
    if (read_small_file(PIB_BASELINE_FILE, saved, sizeof(saved)) && saved[0] == '1') {
        g_baseline = 1;
        char resp[64] = {0};
        (void)run_tracking_control("start", resp, sizeof(resp));
    }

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
                        apply_suppress((uint32_t)lease);
                        reply = "OK SUPPRESSED\n";
                    } else if (strcmp(cmd, "RESTORE") == 0) {
                        apply_restore();
                        reply = "OK RESTORED\n";
                    } else if (strcmp(cmd, "PING") == 0) {
                        reply = "OK PONG\n";
                    }
                    (void)sendto(fd, reply, strlen(reply), 0, (struct sockaddr*)&peer, plen);
                }
            }
        }
        if (g_suppressed && g_lease_deadline_ms > 0 && now_ms() > g_lease_deadline_ms) {
            apply_restore();
        }
    }

    apply_restore();
    close(fd);
    return 0;
}
