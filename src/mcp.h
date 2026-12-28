// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// The MCP endpoint (Model Context Protocol, JSON-RPC over HTTP POST at /mcp): tools that let an AI assistant such as
// Claude see what the radio is and can do, look at the band as a picture and a list of signals, record IQ samples to
// study with its own code, and see who uses the server. Nothing here touches the server's state: the radio tools
// connect to the server as an ordinary OpenShannon client, from a thread of their own, and the monitoring tools are
// handed the status page's JSON.
#include <cstdint>
#include <string>
#include <vector>
#include "json.h"

namespace oss::mcp {

using json::Json;

struct Call {
    Json id;
    bool notification = false;       // no id: nothing is answered
    std::string method;
    Json params;
    std::string tool;                // tools/call: which tool, and its arguments
    Json args;
};

/// A POST body: one JSON-RPC message. false, with error set: it is not one.
bool parse(const std::string& body, Call& out, std::string& error);
/// radio_info, spectrum and capture_iq talk to the radio and take seconds: they run in a thread of their own.
bool needsRadio(const Call& c);
bool isTool(const Call& c, const char* name);
/// initialize, ping, tools/list, and what is not known.
std::string answer(const Call& c);

struct Result {
    std::string text;
    std::vector<uint8_t> png;        // a picture to go with it
    bool failed = false;
    Result() = default;
    Result(std::string t, std::vector<uint8_t> p = {}, bool f = false) : text(std::move(t)), png(std::move(p)), failed(f) {}
};
std::string toolAnswer(const Json& id, const Result& r);
std::string errorAnswer(const Json& id, int code, const std::string& message);

struct RadioAccess {
    std::string host;                // the server's own address, as a client reaches it
    uint16_t port = 0;
    bool mayTune = false;            // the asker may change the radio's settings
    std::string filesDir;            // where recordings are written
    std::string filesUrl;            // how the asker fetches them: the URL of filesDir, without a trailing slash
    bool needsToken = false;         // fetching them needs the web token
};
/// radio_info, spectrum, capture_iq. Blocks while it listens.
Result runRadioTool(const Call& c, const RadioAccess& a);
/// clients and usage, from the status page's own JSON.
Result clients(const std::string& stateJson, const std::string& usageJson);
Result usage(const std::string& visitorsJson, const std::string& listeningJson, int days);
int usageDays(const Call& c);        ///< 7, 30 or 90
/// A recording's file name as the download path may give it: no folders, nothing but [A-Za-z0-9._-].
bool safeFileName(const std::string& name);

constexpr size_t MaxRecordingSamples = 4u << 20;     ///< 32 MB of complex float32 a recording
constexpr int KeptRecordings = 10;

} // namespace oss::mcp
