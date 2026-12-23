// Runs the memory-pressure program: exit codes, argument checking, output.
#include "test_harness.h"
#include "memory_pressure/json.h"
#include "memory_pressure/serialize.h"

#include <cstdio>
#include <string>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#else
#include <sys/wait.h>
#endif

namespace {

struct Run { int code = -1; std::string out; };

// Starts the program and collects everything it prints.
Run run(const std::string& args) {
    Run r;
#ifdef _WIN32
    std::string line = "\"" MP_CLI_PATH "\" " + args;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return r;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOA si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdOutput = si.hStdError = wr;
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessA(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wr);
    if (ok) {
        char buf[4096];
        for (DWORD n = 0; ReadFile(rd, buf, sizeof(buf), &n, nullptr) && n > 0;) r.out.append(buf, n);
        WaitForSingleObject(pi.hProcess, INFINITE);
        DWORD code = 0;
        GetExitCodeProcess(pi.hProcess, &code);
        r.code = static_cast<int>(code);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    CloseHandle(rd);
#else
    std::FILE* p = popen(("\"" MP_CLI_PATH "\" " + args + " 2>&1").c_str(), "r");
    if (!p) return r;
    char buf[4096];
    for (std::size_t n; (n = std::fread(buf, 1, sizeof(buf), p)) > 0;) r.out.append(buf, n);
    const int status = pclose(p);
    r.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
#endif
    return r;
}

bool gives(const std::string& args, int code, const std::string& text) {
    const Run r = run(args);
    if (r.code == code && r.out.find(text) != std::string::npos) return true;
    std::printf("  '%s' -> exit %d: %.400s\n", args.c_str(), r.code, r.out.c_str());
    return false;
}

const std::string kNobody = "0123456789abcdef0123456789abcdef";

// The id of some domain the program can see.
std::string some_domain() {
    const auto j = memory_pressure::json_parse(run("snapshot --json").out);
    const auto s = j ? memory_pressure::snapshot_from_json(*j) : std::nullopt;
    return s && !s->domains.empty() ? s->domains[0].id.to_hex() : std::string();
}

} // namespace

TEST(cli_commands_work) {
    EXPECT(gives("", 0, "usage:"));
    EXPECT(gives("help", 0, "usage:"));
    EXPECT(gives("version", 0, "1.0.0"));
    EXPECT(gives("info", 0, "CUDA:"));
    EXPECT(gives("policy", 0, "revision="));
    EXPECT(gives("observe", 0, "PERSISTENT_STORAGE_CAPACITY"));
    EXPECT(gives("domains", 0, "PERSISTENT_STORAGE_CAPACITY"));
    EXPECT(gives("watch --steps 2 --interval-ms 1", 0, "[1] aggregate="));
    EXPECT(gives("events", 0, "events="));
    EXPECT(gives("stats", 0, "snapshots="));
    EXPECT(gives("selftest", 0, "selftest PASS"));
}

TEST(cli_wrong_arguments_fail) {
    EXPECT(gives("staus", 2, "unknown command 'staus'"));
    EXPECT(gives("status --jsn", 2, "'--jsn'"));
    EXPECT(gives("watch --steps", 2, "--steps needs a value"));
    EXPECT(gives("watch --steps 12abc", 2, "'12abc'"));
    EXPECT(gives("simulate --scenario rapid-spkie", 2, "rapid-spike"));
    EXPECT(gives("budget", 2, "--domain is required"));
    EXPECT(gives("budget --domain " + kNobody + " --hard 8GB", 2, "'8GB'"));
    EXPECT(gives("budget --domain " + kNobody + " --hard 99999999999TiB", 2, "too large"));
    EXPECT(gives("explain --domain xyz", 2, "32 hexadecimal digits"));
}

TEST(cli_unknown_domain_fails) {
    EXPECT(gives("admit --domain " + kNobody + " --bytes 1", 1, "no domain " + kNobody));
    EXPECT(gives("explain --domain " + kNobody, 1, "no domain " + kNobody));
    EXPECT(gives("budget --domain " + kNobody + " --hard 8GiB", 1, "no domain " + kNobody));
}

TEST(cli_budget_shows_its_effect) {
    const std::string id = some_domain();
    EXPECT(!id.empty());
    EXPECT(gives("budget --domain " + id + " --hard 1KiB", 0, "level=EXHAUSTED"));
    EXPECT(gives("budget --domain " + id + " --hard 1024TiB --emergency 1GiB", 0, "level=NORMAL"));
    EXPECT(gives("admit --domain " + id + " --bytes 1KiB", 0, "1.000000 KiB"));
}

TEST(cli_json_is_json) {
    for (const std::string cmd : {"status", "snapshot", "stats"}) {
        const Run r = run(cmd + " --json");
        EXPECT(r.code == 0 && memory_pressure::json_parse(r.out).has_value());
    }
    const Run r = run("events --json");
    EXPECT(r.code == 0 && !r.out.empty());
    for (std::size_t at = 0; at < r.out.size();) {
        const std::size_t end = r.out.find('\n', at);
        EXPECT(memory_pressure::json_parse(r.out.substr(at, end - at)).has_value());
        if (end == std::string::npos) break;
        at = end + 1;
    }
}

TEST(cli_simulates_every_scenario) {
    EXPECT(gives("simulate --scenario pinned-exhaustion --steps 60", 0, "pinned=EXHAUSTED"));
    EXPECT(gives("simulate --scenario persistent-tier --steps 60", 0, "persistent=EXHAUSTED"));
    EXPECT(gives("simulate --scenario multi-gpu --steps 60", 0, "gpu1=EXHAUSTED"));
    EXPECT(gives("simulate --scenario one-recovering --steps 90", 0, "gpu0=EXHAUSTED"));
}
