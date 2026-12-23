// Runs the transfer-fabric program: exit codes and argument checking.
#include "tf_test.hpp"

#include <cstdio>
#include <string>
#if defined(_WIN32)
#define TF_POPEN _popen
#define TF_PCLOSE _pclose
#else
#include <sys/wait.h>
#define TF_POPEN popen
#define TF_PCLOSE pclose
#endif

static bool runs(const std::string& args, int code, const std::string& text) {
    std::string line = "\"" TF_CLI_PATH "\" " + args + " 2>&1";
#if defined(_WIN32)
    line = "\"" + line + "\"";   // cmd.exe strips one pair of quotes
#endif
    std::FILE* p = TF_POPEN(line.c_str(), "r");
    if (!p) return false;
    std::string out;
    char buf[4096];
    for (std::size_t n; (n = std::fread(buf, 1, sizeof(buf), p)) > 0;) out.append(buf, n);
    int got = TF_PCLOSE(p);
#if !defined(_WIN32)
    got = WIFEXITED(got) ? WEXITSTATUS(got) : -1;
#endif
    const bool ok = got == code && out.find(text) != std::string::npos;
    if (!ok) std::printf("  '%s' -> exit %d: %s\n", args.c_str(), got, out.c_str());
    return ok;
}

TF_TEST(cli_commands_work) {
    TF_CHECK(runs("", 0, "transfer-fabric 1.0.0"));
    TF_CHECK(runs("--version", 0, "transfer-fabric 1.0.0"));
    TF_CHECK(runs("--help", 0, "usage: transfer-fabric"));
    TF_CHECK(runs("info --json", 0, "\"version\":\"1.0.0\""));
    TF_CHECK(runs("backends --json", 0, "\"host\""));
    TF_CHECK(runs("devices", 0, ""));
    TF_CHECK(runs("domains --json", 0, "{\"domains\":[\"host_pageable\",\"host_pinned\","));
    TF_CHECK(runs("stats --json", 0, "\"transfers_created\":0"));
    TF_CHECK(runs("plan", 0, "best route:"));
    TF_CHECK(runs("transfer", 0, "state=completed bytes=1048576 verified=1048576"));
    TF_CHECK(runs("selftest", 0, "PASS"));
    TF_CHECK(runs("benchmark", 0, "GiB/s"));
}

TF_TEST(cli_unknown_command_fails) {
    TF_CHECK(runs("trnasfer", 2, "unknown command 'trnasfer'"));
    TF_CHECK(runs("cancel", 2, "unknown command 'cancel'"));
}

TF_TEST(cli_unknown_argument_fails) {
    TF_CHECK(runs("info --jsn", 2, "info does not take '--jsn'"));
    TF_CHECK(runs("transfer a b", 2, "transfer does not take 'a'"));
    TF_CHECK(runs("plan --json", 2, "plan does not take '--json'"));
}

TF_TEST_MAIN()
