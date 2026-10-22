// SPDX-License-Identifier: Apache-2.0
// SPDX-FileCopyrightText: Copyright (c) 2026 NVIDIA CORPORATION & AFFILIATES. All rights reserved.
#include "nbd_faults.hpp"
#include "nbd_timeout.hpp"

#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>

namespace
{

int failures = 0;

void expect(bool cond, const char* what)
{
    if (!cond)
    {
        std::cerr << "FAIL " << what << '\n';
        ++failures;
    }
}

void testDeviceBoundary()
{
    expect(messageNamesNbdDevice("block nbd2: Connection timed out", "nbd2"),
           "nbd2 matches nbd2");
    expect(!messageNamesNbdDevice("block nbd20: Connection timed out", "nbd2"),
           "nbd20 does not match nbd2");
    expect(!messageNamesNbdDevice("block nbd2: Connection timed out", "nbd20"),
           "nbd2 does not match nbd20");
    expect(!messageNamesNbdDevice("block nbd2: Connection timed out", ""),
           "empty device name never matches");
}

void testCollectFiltersAndKeepsTail()
{
    std::string text;
    text += "block nbd2: mounted\n";
    text += "block nbd20: Connection timed out\n";
    text += "6,100,-;[  10.1] nbd2: Connection timed out 0\n";
    for (int i = 1; i <= 9; ++i)
    {
        text += "nbd2: Dead connection ";
        text += std::to_string(i);
        text += '\n';
    }
    text += "prefix-without-early-stamp [late] nbd2: shutting down sockets\n";

    KernelNbdFaultReport report;
    collectKernelNbdFaultLines(report, text, "nbd2");

    expect(report.lines.size() == kernelNbdFaultMaxLines, "keeps last 8 lines");
    expect(report.lines.front() == "nbd2: Dead connection 3",
           "drops the oldest matches");
    expect(report.lines.back().find("shutting down sockets") !=
               std::string::npos,
           "keeps the newest match");
    expect(report.lines.back().find("prefix-without-early-stamp") !=
               std::string::npos,
           "leaves a late bracket in place");

    KernelNbdFaultReport stamped;
    collectKernelNbdFaultLines(
        stamped, "6,100,-;[  10.1] nbd2: Receive control failed\n", "nbd2");
    expect(stamped.lines.size() == 1, "one stamped fault");
    expect(!stamped.lines.empty() && stamped.lines[0].starts_with('['),
           "drops the kmsg prefix before the timestamp");
}

void testChildOutputClassification()
{
    expect(isNbdLinkLossLine("NBD_CMD_READ: Broken pipe"), "broken pipe");
    expect(isNbdLinkLossLine("Connection reset by peer"), "reset");
    expect(isNbdLinkLossLine("kernel returned error"), "kernel returned");
    expect(isNbdLinkLossLine("Kernel call returned"), "Kernel call returned");
    expect(!isNbdLinkLossLine("curl: connected"), "ordinary child line");

    std::string linkLoss;
    std::string childError;
    noteChildOutputLine(linkLoss, childError, "info: started");
    noteChildOutputLine(linkLoss, childError, "error: write reply: Broken pipe");
    noteChildOutputLine(linkLoss, childError, "Connection reset by peer");
    noteChildOutputLine(linkLoss, childError, "error: later failure");

    expect(linkLoss.find("Broken pipe") != std::string::npos,
           "first link-loss line is kept");
    expect(linkLoss.find("Connection reset") == std::string::npos,
           "later link-loss line does not replace the first");
    expect(childError == "error: later failure",
           "latest error: line is kept");
}

struct ScriptedKernelLog
{
    int sizeResult = 0;
    int readResult = 0;
    int readLength = -1;
    std::string payload;
    int operator()(int command, char* buffer, int length)
    {
        if (command == kernelLogSizeCommand)
        {
            return sizeResult;
        }
        readLength = length;
        if (readResult < 0)
        {
            errno = EIO;
            return -1;
        }
        const int count = readResult < static_cast<int>(payload.size())
                              ? readResult
                              : static_cast<int>(payload.size());
        if (count > 0)
        {
            std::memcpy(buffer, payload.data(), static_cast<std::size_t>(count));
        }
        return count;
    }
};

// A stalled HTTPS range read is not an NBD disconnect until it exceeds
// the value passed as nbd-client -t. The old code parsed Timeout and then
// always passed 30.
void testSlowReadStaysInsideNbdTimeout()
{
    expect(effectiveNbdClientTimeoutSec(std::nullopt) == 300,
           "missing Timeout uses 300");
    expect(effectiveNbdClientTimeoutSec(0) == 300, "zero Timeout uses 300");
    expect(effectiveNbdClientTimeoutSec(-1) == 300,
           "negative Timeout uses 300");
    expect(effectiveNbdClientTimeoutSec(30) == 30, "explicit 30 is honored");
    expect(effectiveNbdClientTimeoutSec(300) == 300, "explicit 300 is honored");

    constexpr int artifactoryStallSec = 90;
    const int timeout = effectiveNbdClientTimeoutSec(std::nullopt);
    expect(artifactoryStallSec < timeout,
           "a 90s read finishes inside the default timeout");
    expect(artifactoryStallSec > 30,
           "the same read exceeds the old hardcoded 30s timeout");
}

std::filesystem::path sourceTree()
{
#ifdef VIRTUAL_MEDIA_SOURCE_DIR
    return VIRTUAL_MEDIA_SOURCE_DIR;
#else
    return std::filesystem::path(__FILE__).parent_path().parent_path();
#endif
}

std::string readText(const std::filesystem::path& path)
{
    std::ifstream in(path);
    std::ostringstream text;
    text << in.rdbuf();
    return text.str();
}

void testShippedTimeoutIsPassedToNbdClient()
{
    const std::string json = readText(sourceTree() / "virtual-media.json");
    expect(!json.empty(), "virtual-media.json is readable");
    int timeouts = 0;
    const std::string marker = "\"Timeout\": ";
    for (std::size_t pos = 0; (pos = json.find(marker, pos)) != std::string::npos;
         pos += marker.size())
    {
        const std::string value = json.substr(pos + marker.size());
        const bool threeHundred =
            value.starts_with("300") &&
            (value.size() == 3 ||
             (value[3] < '0' || value[3] > '9'));
        expect(threeHundred, "each Timeout value is 300");
        ++timeouts;
    }
    expect(timeouts == 3, "Slot_0, USB1, and USB2 set Timeout");

    const std::string config =
        readText(sourceTree() / "src" / "configuration.hpp");
    const auto toArgs = config.find("toArgs");
    const auto ret = config.find("return args;", toArgs);
    expect(toArgs != std::string::npos && ret != std::string::npos,
           "toArgs is present");
    const std::string body = config.substr(toArgs, ret - toArgs);
    expect(body.find("effectiveTimeoutSec") != std::string::npos,
           "toArgs passes effectiveTimeoutSec to nbd-client");
    expect(body.find("\"30\"") == std::string::npos,
           "toArgs does not hardcode -t 30");
    expect(body.find("\"-t\"") != std::string::npos,
           "toArgs still passes -t");
}

void testLiveTransferIsNotASocketFault()
{
    KernelNbdFaultReport report;
    collectKernelNbdFaultLines(
        report,
        "block nbd2: detected capacity change from 0 to 1073741824\n",
        "nbd2");
    expect(report.lines.empty(),
           "a live nbd device is not recorded as a socket fault");
}

void testReadRecentKernelNbdFaults()
{
    errno = EACCES;
    ScriptedKernelLog denied;
    denied.sizeResult = -1;
    const KernelNbdFaultReport closed =
        readRecentKernelNbdFaults("nbd2", denied);
    expect(!closed.opened, "size failure does not open the report");
    expect(closed.openErrno == EACCES, "size failure keeps errno");

    ScriptedKernelLog unread;
    unread.sizeResult = 64;
    unread.readResult = -1;
    const KernelNbdFaultReport failedRead =
        readRecentKernelNbdFaults("nbd2", unread);
    expect(!failedRead.opened, "read failure does not open the report");
    expect(failedRead.openErrno == EIO, "read failure records EIO");
    expect(unread.readLength == 64, "small ring is read in full");

    ScriptedKernelLog capped;
    capped.sizeResult = static_cast<int>(maxKernelLogBytes) + 100;
    capped.payload = "block nbd20: Connection timed out\n"
                     "block nbd2: Connection timed out\n";
    capped.readResult = static_cast<int>(capped.payload.size());
    const KernelNbdFaultReport faults =
        readRecentKernelNbdFaults("nbd2", capped);
    expect(capped.readLength == static_cast<int>(maxKernelLogBytes),
           "ring read is capped");
    expect(faults.opened, "successful read opens the report");
    expect(faults.lines.size() == 1, "stubbed ring keeps only nbd2");
    expect(!faults.lines.empty() &&
               faults.lines[0].find("nbd2: Connection timed out") !=
                   std::string::npos,
           "stubbed ring keeps the nbd2 fault");
}

} // namespace

int main()
{
    testDeviceBoundary();
    testCollectFiltersAndKeepsTail();
    testChildOutputClassification();
    testSlowReadStaysInsideNbdTimeout();
    testShippedTimeoutIsPassedToNbdClient();
    testLiveTransferIsNotASocketFault();
    testReadRecentKernelNbdFaults();
    if (failures != 0)
    {
        std::cerr << failures << " failure(s)\n";
        return EXIT_FAILURE;
    }
    return EXIT_SUCCESS;
}
