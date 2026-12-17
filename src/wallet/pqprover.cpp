// Copyright (c) 2026 The OrganicLife Coin developers
// Distributed under the MIT software license, see the accompanying file COPYING.
#include <config/pivx-config.h>
#include <wallet/pqprover.h>
#if defined(ENABLE_WALLET) && defined(ENABLE_PQ_SHIELDED_EXPERIMENT)
#include <crypto/common.h>
#include <olc_pqsh_experiment.h>
#include <sodium.h>
#include <chrono>
#include <cerrno>

#if defined(__APPLE__) || defined(__linux__)
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <sys/ptrace.h>
#endif
#ifdef __linux__
#include <dlfcn.h>
#include <sys/prctl.h>
#endif

namespace pqshwallet {
namespace {
// One private, duplex socket. Nothing sensitive in arguments, environment,
// stdout, logs, or temporary files. Neither end accepts arbitrary frame sizes.
struct Socket {
    int fd;
    ~Socket() { if (fd >= 0) close(fd); }
};
struct Child {
    pid_t pid;
    ~Child() {
        if (pid <= 0) return;
        kill(pid, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
    }
};
class Channel {
    const int fd;
    const std::atomic<bool>& cancelled;
    const std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::now() + std::chrono::minutes(10);
    bool Ready(short event) const {
        while (!cancelled && std::chrono::steady_clock::now() < deadline) {
            pollfd p{fd, event, 0};
            const int result = poll(&p, 1, 200);
            if (result > 0) return (p.revents & event) != 0;
            if (result < 0 && errno != EINTR) return false;
        }
        return false;
    }
    bool Read(unsigned char* data, size_t n) const {
        while (n && Ready(POLLIN)) {
            const auto used = recv(fd, data, n, MSG_DONTWAIT);
            if (used < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (used <= 0) return false;
            data += used;
            n -= used;
        }
        return n == 0;
    }
    bool Write(const unsigned char* data, size_t n) const {
        while (n && Ready(POLLOUT)) {
            const auto used = send(fd, data, n, MSG_NOSIGNAL | MSG_DONTWAIT);
            if (used < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (used <= 0) return false;
            data += used;
            n -= used;
        }
        return n == 0;
    }
public:
    Channel(int socket, const std::atomic<bool>& stop) : fd(socket), cancelled(stop) {}
    template <typename T> bool Receive(T& bytes, size_t max) const {
        unsigned char header[4];
        if (!Read(header, 4)) return false;
        const auto n = ReadLE32(header);
        if (!n || n > max) return false;
        bytes.resize(n);
        return Read(bytes.data(), n);
    }
    template <typename T> bool Send(const T& bytes) const {
        unsigned char header[4];
        WriteLE32(header, bytes.size());
        return Write(header, 4) && Write(bytes.data(), bytes.size());
    }
};
}

int WorkerMain()
{
    const auto clampLimit = [](int resource, rlim_t target) -> bool {
        rlimit current{};
        if (getrlimit(resource, &current) != 0) return false;
        rlimit next{target, target};
        if (current.rlim_max != RLIM_INFINITY && next.rlim_max > current.rlim_max) next.rlim_max = current.rlim_max;
        if (next.rlim_cur > next.rlim_max) next.rlim_cur = next.rlim_max;
        return setrlimit(resource, &next) == 0;
    };
    if (!clampLimit(RLIMIT_CORE, 0) || !clampLimit(RLIMIT_CPU, 900) || sodium_init() < 0) return 1;
#ifdef __linux__
    prctl(PR_SET_DUMPABLE, 0, 0, 0, 0);
    if (!clampLimit(RLIMIT_AS, 12ULL << 30)) return 1;
#elif defined(__APPLE__)
    ptrace(PT_DENY_ATTACH, 0, nullptr, 0);
#endif
    std::atomic<bool> stop{false};
    Channel channel(STDIN_FILENO, stop);
    Secret request;
    if (!channel.Receive(request, OLC_PQSH_EXPERIMENT_MAX_REQUEST_BYTES)) return 1;
    pqshielded::Bytes statement(pqshielded::MAX_STATEMENT), proof(pqshielded::MAX_PROOF);
    size_t s = 0, p = 0;
    if (olc_pqsh_prove_payment(request.data(), request.size(), statement.data(), statement.size(),
            &s, proof.data(), proof.size(), &p) != 1 || !s || s > statement.size() || !p || p > proof.size()) return 1;
    Secret{}.swap(request);
    statement.resize(s);
    proof.resize(p);
    return channel.Send(statement) && channel.Send(proof) ? 0 : 1;
}

pqshielded::Payload RunWorker(const Secret& request, const std::atomic<bool>& cancelled)
{
    if (cancelled || request.empty() || request.size() > OLC_PQSH_EXPERIMENT_MAX_REQUEST_BYTES) return {};
    char path[4096] = "/proc/self/exe";
#ifdef __APPLE__
    uint32_t length = sizeof(path);
    if (_NSGetExecutablePath(path, &length) != 0 || path[0] != '/') return {};
#endif
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) return {};
    Socket local{fds[0]}, remote{fds[1]};
    if (local.fd <= 2 || remote.fd <= 2 || fcntl(local.fd, F_SETFD, FD_CLOEXEC) ||
        fcntl(remote.fd, F_SETFD, FD_CLOEXEC)) return {};
    posix_spawn_file_actions_t actions;
    if (posix_spawn_file_actions_init(&actions)) return {};
    posix_spawnattr_t attr;
    if (posix_spawnattr_init(&attr)) {
        posix_spawn_file_actions_destroy(&actions);
        return {};
    }
    bool ok = !posix_spawn_file_actions_adddup2(&actions, remote.fd, STDIN_FILENO) &&
              !posix_spawn_file_actions_addopen(&actions, STDOUT_FILENO, "/dev/null", O_WRONLY, 0) &&
              !posix_spawn_file_actions_addopen(&actions, STDERR_FILENO, "/dev/null", O_WRONLY, 0);
#ifdef __APPLE__
    ok &= posix_spawnattr_setflags(&attr, POSIX_SPAWN_CLOEXEC_DEFAULT) == 0;
#elif defined(__GLIBC__)
    // Release binaries built with older headers can run on newer glibc.
    // Never spawn a worker unless we can close all inherited descriptors.
    using AddCloseFrom = int (*)(posix_spawn_file_actions_t*, int);
    auto add_close_from = reinterpret_cast<AddCloseFrom>(
        dlsym(RTLD_DEFAULT, "posix_spawn_file_actions_addclosefrom_np"));
    ok = ok && add_close_from && add_close_from(&actions, 3) == 0;
#else
    ok = false;
#endif
    char mode[] = "--pq-proof-worker";
    char threads[] = "RAYON_NUM_THREADS=2";
    char* args[] = {path, mode, nullptr};
    // Recompute the low-degree extended trace instead of retaining the
    // multi-gigabyte cache. This does not change the proof transcript.
    char trace[] = "TVM_LDE_TRACE=no_cache";
    char* env[] = {threads, trace, nullptr};
    pid_t pid = -1;
    ok = ok && !posix_spawn(&pid, path, &actions, &attr, args, env);
    posix_spawn_file_actions_destroy(&actions);
    posix_spawnattr_destroy(&attr);
    if (!ok) return {};
    Child child{pid};
    close(remote.fd);
    remote.fd = -1;
    Channel channel(local.fd, cancelled);
    pqshielded::Payload result;
    if (!channel.Send(request) || !channel.Receive(result.statement, pqshielded::MAX_STATEMENT) ||
        !channel.Receive(result.proof, pqshielded::MAX_PROOF)) return {};
    int status{};
    pid_t waited;
    do { waited = waitpid(pid, &status, 0); } while (waited < 0 && errno == EINTR);
    child.pid = -1;
    if (waited != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0 || cancelled) return {};
    return result;
}
}
#else
namespace pqshwallet {
int WorkerMain() { return 1; }
pqshielded::Payload RunWorker(const Secret&, const std::atomic<bool>&) { return {}; }
}
#endif
#endif
