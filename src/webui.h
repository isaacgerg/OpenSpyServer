// SPDX-License-Identifier: AGPL-3.0-only
#pragma once
// Embedded zero-dependency HTTP/1.1 + Server-Sent Events (SSE) handler and
// single-page real-time dashboard served on the same multiplexed TCP port.
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <string_view>
#include <vector>

namespace oss::web {

struct HttpRequest {
    std::string method;
    std::string path;
    std::map<std::string, std::string> headers; // lower-cased keys
    std::string body;
};

enum class HttpParse { Ok, NeedMore, Bad };

constexpr size_t MaxHttpHeaderBytes = 16384;
constexpr size_t MaxHttpBodyBytes = 65536;

/// Parses one HTTP/1.1 request from data[0..n). Advances consumed on Ok.
HttpParse parseHttpRequest(const uint8_t* data, size_t n, HttpRequest& out, size_t& consumed);

/// Builds an HTTP/1.1 response with Content-Length and Connection: close.
std::string httpResponse(int statusCode, const char* statusText, const char* contentType,
                         std::string_view body, const char* extraHeaders = nullptr);

/// Builds the HTTP/1.1 response headers for an SSE stream (text/event-stream).
std::string sseHeaders();

/// Formats a single SSE data event ("data: <json>\n\n").
std::string sseEvent(std::string_view json);

/// Escapes a string for safe inclusion inside a JSON string literal.
std::string jsonEscape(std::string_view s);

/// Parses a flat JSON object (string/number/bool values) into key->raw-value pairs.
/// Returns false if the input is not a valid flat JSON object.
bool parseFlatJsonObject(std::string_view json, std::map<std::string, std::string>& out);

/// Extracts Bearer or X-Auth-Token value from request headers (empty if absent).
std::string extractAuthToken(const HttpRequest& req);
/// Whether a request may come from the server's own page or a plain program. A browser says which site asks (Origin),
/// and by which name it reached the server (Host): another site's page has another Origin, and one that has pointed its
/// own name at this address has a name that is neither an address, nor local, nor one of `names`.
bool fromOwnPage(const HttpRequest& req, const std::vector<std::string>& names);

/// Returns the self-contained HTML/CSS/JS dashboard page.
std::string_view dashboardHtml();

/// The coasts of the world as an SVG path, for the page's map (worldmap.cpp).
std::string_view worldPath();

struct ClientSnapshot {
    uint64_t id = 0;
    std::string peer;
    std::string protocol;     // "OpenShannon v1", "OpenShannon v2", "SpyServer"
    std::string name;
    std::string place;        // "City, Region, Country", or empty if not known
    std::string format;       // e.g. "Full IQ · Float32" or "Full IQ · floor:6 (auto)"
    std::string packing;      // how its Iq blocks are packed, e.g. "rice" or "arith+zstd"; empty for SpyServer
    double tunedHz = 0;       // the middle of its samples; 0 while it receives none
    bool inBand = true;       // whether that is in the radio's band
    uint32_t connectedSec = 0;
    bool canControl = false;
    bool controlGiven = false;   // the owner handed it control on the page, and it still has it
    bool home = true;
    bool fftOnly = false;
    uint64_t samplesToday = 0, budgetUsed = 0;   // of its address, since midnight
    bool streaming = false;
    uint32_t rate = 0;
    uint32_t decimation = 0;
    double txMbps = 0;
    uint64_t droppedSamples = 0;
    double queueFillPct = 0;
    uint32_t historyStepSec = 1;
    std::vector<double> txHistoryMbps; // up to 10 minutes of per-client traffic
};

struct LogEntry {
    int64_t time = 0;               ///< seconds since 1970
    std::string ip;
    std::string msg;
};

struct StateSnapshot {
    std::string serverVersion;
    std::string deviceName;
    std::string serial;
    std::string firmware;
    std::string station;
    std::string antenna;
    bool radioRunning = false;
    double centreHz = 0;
    uint32_t rate = 0;
    std::vector<uint32_t> rates;
    double minHz = 0;
    double maxHz = 0;
    std::vector<float> attSteps;       // the attenuator settings the radio has, dB
    bool hasAgc = true, hasLna = true;
    float attDb = 0;
    bool agc = false;
    bool lna = false;
    std::string quality;
    std::string coding;
    double bufferSeconds = 5.0;
    uint32_t fftSize = 1024;
    uint32_t fftFps = 20;
    bool allowControl = true;
    bool hideSerial = true;
    bool readOnly = false;
    bool authRequired = false;
    uint64_t budgetSamples = 0;
    uint32_t budgetFreeRate = 0;
    uint64_t radioLost = 0;
    uint64_t rfClipped = 0;
    double totalTxMbps = 0;
    double streamMbps = 0;
    double bitsPerSample = 0;
    double encodeMs = 0;
    std::vector<float> psdDb;          // live 256-bin PSD in dBFS spanning [centre - rate/2, centre + rate/2]
    std::vector<ClientSnapshot> clients;
    std::vector<LogEntry> events;
};

/// Serializes StateSnapshot to a JSON object string.
std::string serializeStateJson(const StateSnapshot& st);

} // namespace oss::web
