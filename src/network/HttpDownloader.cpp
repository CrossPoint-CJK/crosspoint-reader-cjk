#include "HttpDownloader.h"

#include <Arduino.h>
#include <Logging.h>
#include <Memory.h>
#include <base64.h>

#include <functional>
#include <string>

#include "NetHeadroom.h"
#include "util/TaskWatchdog.h"

#if defined(FREEINK_NET_WOLFSSL)
#include <SecureHttpClient.h>
#include <esp_heap_caps.h>

extern "C" void wolfSSL_Arduino_Serial_Print(const char* const msg) { LOG_DBG("WOLFSSL", "%s", msg); }
#else
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#endif

namespace {
#if !defined(FREEINK_NET_WOLFSSL)
// RX holds the response headers. Smaller buffers leave enough contiguous heap
// for mbedTLS on redirect-heavy OPDS feeds while still preserving the headers
// we read directly (Location, Content-Length).
constexpr int HTTP_RX_BUF = 2048;
constexpr int HTTP_TX_BUF = 512;
#endif
// Per-socket-op timeout. Some OPDS download endpoints are slow to send headers
// (>15s) and chunked catalogs stall mid-body, so 15s killed them. 60s gives
// slow servers room. esp_http_client's timeout_ms is uint32, so unlike Arduino
// HTTPClient's uint16 setTimeout it doesn't silently truncate.
constexpr int HTTP_TIMEOUT_MS = 60000;
constexpr size_t READ_CHUNK = 1024;
constexpr int MAX_REDIRECTS = 5;

struct Sink {
  std::function<bool(const uint8_t*, size_t)> write;  // returns false to abort the transfer
  HttpDownloader::ProgressCallback progress;
  HttpDownloader::CancelCallback cancel;
  bool* cancelFlag = nullptr;
  size_t total = 0;
  size_t downloaded = 0;
  size_t maxBytes = 0;
};

bool exceedsLimit(const Sink& sink, const size_t len) {
  return sink.maxBytes != 0 && (sink.downloaded > sink.maxBytes || len > sink.maxBytes - sink.downloaded);
}

bool isRedirect(int status) {
  return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

bool isCancelled(Sink& sink) {
  if (sink.cancel && sink.cancel()) return true;
  return sink.cancelFlag && *sink.cancelFlag;
}

#if defined(FREEINK_NET_WOLFSSL)
bool shouldUseTls12(const std::string& url) {
  // TLS 1.3 record processing needs more contiguous heap than remains after
  // WiFi startup on X4-class targets (field: wolfSSL_connect -125 MEMORY_E on
  // the OTA release check at free=36668/max=31732). GitHub endpoints and
  // workers.dev support TLS 1.2 and carry essentially all of our TLS traffic.
  // Note: "github.com" does not match "githubusercontent.com" (release CDN),
  // so both are listed.
  return url.find("api.github.com") != std::string::npos || url.find("github.com") != std::string::npos ||
         url.find("githubusercontent.com") != std::string::npos || url.find(".workers.dev/") != std::string::npos;
}

void addBasicAuthorization(freeink::SecureHttpClient& http, const std::string& username, const std::string& password) {
  if (username.empty() || password.empty()) return;
  const std::string credentials = username + ":" + password;
  const String encoded = base64::encode(credentials.c_str());
  http.addHeader("Authorization", std::string("Basic ") + encoded.c_str());
}

NetHeadroom readNetHeadroom() {
  return {static_cast<uint32_t>(heap_caps_get_free_size(MALLOC_CAP_8BIT)),
          static_cast<uint32_t>(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT))};
}

// Hard floor before starting TLS. Below it the handshake either fails with
// -125 MEMORY_E or aborts in std::bad_alloc; failing here keeps the heap for the
// caller's clean error path and never allocates a body buffer.
bool ensureTlsHeadroom() {
  const NetHeadroom headroom = readNetHeadroom();
  if (tlsHeadroomSufficient(headroom)) return true;
  LOG_ERR("NET", "tls headroom insufficient free=%u max=%u (need free>=%u max>=%u)", headroom.freeBytes,
          headroom.maxAllocBytes, static_cast<unsigned>(NET_TLS_MIN_FREE_BYTES),
          static_cast<unsigned>(NET_TLS_MIN_MAX_ALLOC_BYTES));
  return false;
}

HttpDownloader::DownloadError runGetWolf(const std::string& startUrl, const std::string& username,
                                         const std::string& password, Sink& sink) {
  if (!ensureTlsHeadroom()) return HttpDownloader::HTTP_ERROR;
  if (shouldUseTls12(startUrl) && sink.maxBytes != 0) {
    constexpr size_t RANGE_BYTES = 32 * 1024;
    size_t expectedTotal = 0;
    while (expectedTotal == 0 || sink.downloaded < expectedTotal) {
      if (isCancelled(sink)) return HttpDownloader::ABORTED;
      const size_t rangeStart = sink.downloaded;
      const size_t upperBound = expectedTotal == 0 ? sink.maxBytes : expectedTotal;
      const size_t rangeEnd = std::min(rangeStart + RANGE_BYTES, upperBound) - 1;

      freeink::SecureHttpClient part;
      part.setTimeout(HTTP_TIMEOUT_MS);
      part.setInsecure();
      part.setTls12Only(true);
      part.setFollowRedirects(0);
      part.setReuse(false);
      if (!part.begin(startUrl)) return HttpDownloader::HTTP_ERROR;
      part.addHeader("Range", "bytes=" + std::to_string(rangeStart) + "-" + std::to_string(rangeEnd));
      part.setUserAgent("CrossPoint-ESP32-" CROSSPOINT_VERSION);
      addBasicAuthorization(part, username, password);
      LOG_DBG("HTTP", "wolfSSL range GET: %zu-%zu free=%u maxblk=%u", rangeStart, rangeEnd,
              (unsigned)esp_get_free_heap_size(), (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

      const size_t downloadedBefore = sink.downloaded;
      const int status = part.GET(
          [&part, &sink](const uint8_t* data, size_t len) {
            if (part.getStatus() != 206) return false;
            resetTaskWatchdogIfSubscribed();
            if (exceedsLimit(sink, len) || !sink.write(data, len)) return false;
            sink.downloaded += len;
            return true;
          },
          [&sink]() { return isCancelled(sink); });
      resetTaskWatchdogIfSubscribed();

      if (part.aborted()) return HttpDownloader::ABORTED;
      if (status != 206 || part.callbackAborted() || !part.responseComplete()) {
        LOG_ERR("HTTP", "wolfSSL range failed: status=%d got=%zu requested=%zu-%zu", status, sink.downloaded,
                rangeStart, rangeEnd);
        return HttpDownloader::HTTP_ERROR;
      }

      size_t responseStart = 0;
      size_t responseEnd = 0;
      size_t responseTotal = 0;
      if (!part.getContentRange(responseStart, responseEnd, responseTotal) || responseStart != rangeStart ||
          responseEnd != std::min(rangeEnd, responseTotal - 1) || responseTotal > sink.maxBytes ||
          sink.downloaded - downloadedBefore != responseEnd - responseStart + 1) {
        LOG_ERR("HTTP", "Invalid Content-Range for requested bytes %zu-%zu", rangeStart, rangeEnd);
        return HttpDownloader::HTTP_ERROR;
      }
      if (expectedTotal != 0 && responseTotal != expectedTotal) {
        LOG_ERR("HTTP", "Content-Range total changed: %zu -> %zu", expectedTotal, responseTotal);
        return HttpDownloader::HTTP_ERROR;
      }
      expectedTotal = responseTotal;
      sink.total = expectedTotal;
      if (sink.progress) sink.progress(sink.downloaded, sink.total);
      part.end();
      delay(1);
    }
    return sink.downloaded == expectedTotal ? HttpDownloader::OK : HttpDownloader::HTTP_ERROR;
  }

  std::string url = startUrl;
  for (int hop = 0; hop <= MAX_REDIRECTS; ++hop) {
    freeink::SecureHttpClient http;
    http.setTimeout(HTTP_TIMEOUT_MS);
    http.setInsecure();
    http.setFollowRedirects(0);
    http.setReuse(false);
    // Honor the TLS 1.2 host list on the plain GET path too, not just the
    // range path: the release-check field failure above happened exactly
    // here, on the auto-negotiated TLS 1.3 handshake.
    http.setTls12Only(shouldUseTls12(url));
    if (!http.begin(url)) {
      LOG_ERR("HTTP", "wolfSSL bad URL: %s", url.c_str());
      return HttpDownloader::HTTP_ERROR;
    }
    http.setUserAgent("CrossPoint-ESP32-" CROSSPOINT_VERSION);
    if (url.find("api.github.com") != std::string::npos) {
      http.addHeader("Accept", "application/vnd.github.raw");
    }
    addBasicAuthorization(http, username, password);

    LOG_DBG("HTTP", "wolfSSL GET: %s", url.c_str());
    resetTaskWatchdogIfSubscribed();
    const int status = http.GET(
        [&http, &sink](const uint8_t* data, size_t len) {
          if (http.getStatus() != 200) return true;
          resetTaskWatchdogIfSubscribed();
          if (sink.total == 0 && http.hasContentLength()) sink.total = http.getContentLength();
          if (exceedsLimit(sink, len) || !sink.write(data, len)) return false;
          sink.downloaded += len;
          if (sink.progress && sink.total > 0) sink.progress(sink.downloaded, sink.total);
          return true;
        },
        [&sink]() { return isCancelled(sink); });
    resetTaskWatchdogIfSubscribed();

    if (http.aborted()) return HttpDownloader::ABORTED;
    if (status < 0) {
      LOG_ERR("HTTP", "wolfSSL request failed: %s", url.c_str());
      return HttpDownloader::HTTP_ERROR;
    }
    if (isRedirect(status)) {
      const std::string location = http.getHeader("location");
      http.end();
      if (location.empty() || !freeink::SecureHttpClient::resolveUrl(url, location, url)) {
        LOG_ERR("HTTP", "wolfSSL bad redirect: %d", status);
        return HttpDownloader::HTTP_ERROR;
      }
      continue;
    }
    if (status != 200) {
      LOG_ERR("HTTP", "wolfSSL unexpected status: %d", status);
      return HttpDownloader::HTTP_ERROR;
    }
    if (http.callbackAborted()) return HttpDownloader::FILE_ERROR;
    if (!http.responseComplete()) {
      LOG_ERR("HTTP", "wolfSSL incomplete: got %zu of %zu bytes", sink.downloaded, sink.total);
      return HttpDownloader::HTTP_ERROR;
    }
    if (http.hasContentLength() && sink.downloaded != http.getContentLength()) {
      LOG_ERR("HTTP", "wolfSSL length mismatch: got %zu of %zu bytes", sink.downloaded, http.getContentLength());
      return HttpDownloader::HTTP_ERROR;
    }
    return HttpDownloader::OK;
  }
  LOG_ERR("HTTP", "too many redirects");
  return HttpDownloader::HTTP_ERROR;
}
#endif

#if !defined(FREEINK_NET_WOLFSSL)
// Streams a GET body through sink.write in READ_CHUNK pieces. Uses the manual
// open/fetch_headers/read path rather than esp_http_client_perform(): perform()
// pushes the whole body through an event callback and reports a chunked body
// that ends early as ESP_ERR_HTTP_INCOMPLETE_DATA, whereas the read loop streams
// large/slow files and surfaces a short read directly.
HttpDownloader::DownloadError runGet(const std::string& url, const std::string& username, const std::string& password,
                                     Sink& sink) {
  if (url.rfind("https://", 0) == 0 && !ensureTlsHeadroom()) return HttpDownloader::HTTP_ERROR;
  esp_http_client_config_t config = {};
  config.url = url.c_str();
  config.buffer_size = HTTP_RX_BUF;
  config.buffer_size_tx = HTTP_TX_BUF;
  config.timeout_ms = HTTP_TIMEOUT_MS;
  // Verify HTTPS against the bundled CA roots. This build has esp-tls
  // CONFIG_ESP_TLS_INSECURE off, so an unverified TLS handshake can't be set
  // up at all; the model is public servers over verified https and local
  // servers over plain http (esp_http_client picks the transport from the URL
  // scheme, so http:// needs no cert config). The prior setInsecure() worked
  // only because Arduino's ssl_client drives mbedtls directly.
  config.crt_bundle_attach = esp_crt_bundle_attach;
  config.keep_alive_enable = true;

  esp_http_client_handle_t client = esp_http_client_init(&config);
  if (!client) {
    LOG_ERR("HTTP", "client init failed");
    return HttpDownloader::HTTP_ERROR;
  }

  esp_http_client_set_header(client, "User-Agent", "CrossPoint-ESP32-" CROSSPOINT_VERSION);
  if (!username.empty() && !password.empty()) {
    // Preemptive Basic auth, like the prior addHeader; don't wait for a 401.
    const std::string credentials = username + ":" + password;
    const String header = "Basic " + base64::encode(credentials.c_str());
    esp_http_client_set_header(client, "Authorization", header.c_str());
  }

  // open()/read() does not auto-follow redirects (only perform() does), so step
  // 30x responses manually. OPDS download endpoints and the GitHub release CDN
  // both redirect.
  esp_err_t err = esp_http_client_open(client, 0);
  if (err != ESP_OK) {
    LOG_ERR("HTTP", "open failed: %s", esp_err_to_name(err));
    esp_http_client_cleanup(client);
    return HttpDownloader::HTTP_ERROR;
  }
  resetTaskWatchdogIfSubscribed();
  int64_t contentLength = esp_http_client_fetch_headers(client);
  resetTaskWatchdogIfSubscribed();
  int status = esp_http_client_get_status_code(client);
  for (int hop = 0; isRedirect(status) && hop < MAX_REDIRECTS; ++hop) {
    if (esp_http_client_set_redirection(client) != ESP_OK) break;
    esp_http_client_close(client);
    err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
      LOG_ERR("HTTP", "redirect open failed: %s", esp_err_to_name(err));
      esp_http_client_cleanup(client);
      return HttpDownloader::HTTP_ERROR;
    }
    resetTaskWatchdogIfSubscribed();
    contentLength = esp_http_client_fetch_headers(client);
    resetTaskWatchdogIfSubscribed();
    status = esp_http_client_get_status_code(client);
  }

  if (status != 200) {
    LOG_ERR("HTTP", "unexpected status: %d", status);
    esp_http_client_cleanup(client);
    return HttpDownloader::HTTP_ERROR;
  }

  // fetch_headers returns 0 for a chunked response (no Content-Length); leave
  // total at 0 so progress stays silent and the size check is skipped.
  sink.total = contentLength > 0 ? static_cast<size_t>(contentLength) : 0;
  if (sink.maxBytes != 0 && sink.total > sink.maxBytes) {
    LOG_ERR("HTTP", "response exceeds %zu byte limit", sink.maxBytes);
    esp_http_client_cleanup(client);
    return HttpDownloader::FILE_ERROR;
  }

  auto buf = makeUniqueNoThrow<char[]>(READ_CHUNK);
  if (!buf) {
    LOG_ERR("HTTP", "OOM: %u byte read buffer", (unsigned)READ_CHUNK);
    esp_http_client_cleanup(client);
    return HttpDownloader::HTTP_ERROR;
  }

  while (true) {
    resetTaskWatchdogIfSubscribed();
    if (isCancelled(sink)) {
      esp_http_client_cleanup(client);
      return HttpDownloader::ABORTED;
    }
    const int read = esp_http_client_read(client, buf.get(), READ_CHUNK);
    if (read < 0) {
      LOG_ERR("HTTP", "read error after %zu bytes", sink.downloaded);
      esp_http_client_cleanup(client);
      return HttpDownloader::HTTP_ERROR;
    }
    if (read == 0) break;  // all data received
    if (exceedsLimit(sink, static_cast<size_t>(read))) {
      LOG_ERR("HTTP", "response exceeds %zu byte limit", sink.maxBytes);
      esp_http_client_cleanup(client);
      return HttpDownloader::FILE_ERROR;
    }
    if (!sink.write(reinterpret_cast<const uint8_t*>(buf.get()), read)) {
      esp_http_client_cleanup(client);
      return HttpDownloader::FILE_ERROR;
    }
    sink.downloaded += read;
    if (sink.progress && sink.total > 0) sink.progress(sink.downloaded, sink.total);
    yield();
  }

  const bool complete = esp_http_client_is_complete_data_received(client);
  esp_http_client_cleanup(client);
  if (!complete) {
    LOG_ERR("HTTP", "incomplete: got %zu of %zu bytes", sink.downloaded, sink.total);
    return HttpDownloader::HTTP_ERROR;
  }
  return HttpDownloader::OK;
}
#endif  // !FREEINK_NET_WOLFSSL

// All HTTP(S) fetches go through wolfSSL when it is the active TLS stack: it
// speaks TLS 1.3 and reads large bodies from servers where the esp_http_client/
// mbedTLS path fails to connect or stalls mid-stream. Plain-http URLs still use a
// WiFiClient inside runGetWolf, so this is safe for non-TLS targets too.
HttpDownloader::DownloadError runGetSecure(const std::string& url, const std::string& username,
                                           const std::string& password, Sink& sink) {
#if defined(FREEINK_NET_WOLFSSL)
  return runGetWolf(url, username, password, sink);
#else
  return runGet(url, username, password, sink);
#endif
}
}  // namespace

void HttpDownloader::logHeapPoint(const char* phase) {
#if defined(ENABLE_SERIAL_LOG)
  const NetHeadroom headroom = readNetHeadroom();
  LOG_INF("HEAP", "%s free=%u max=%u maxAlloc=%u", phase, headroom.freeBytes, headroom.maxAllocBytes,
          static_cast<unsigned>(ESP.getMaxAllocHeap()));
#else
  (void)phase;
#endif
}

bool HttpDownloader::fetchUrl(const std::string& url, Stream& outContent, const std::string& username,
                              const std::string& password) {
  LOG_DBG("HTTP", "Fetching: %s", url.c_str());
  Sink sink;
  sink.write = [&outContent](const uint8_t* data, size_t len) { return outContent.write(data, len) == len; };
  return runGetSecure(url, username, password, sink) == OK;
}

bool HttpDownloader::fetchUrl(const std::string& url, std::string& outContent, const std::string& username,
                              const std::string& password) {
  LOG_DBG("HTTP", "Fetching: %s", url.c_str());
  outContent.clear();  // start clean; the sink appends, so don't carry prior content
  Sink sink;
  sink.write = [&outContent](const uint8_t* data, size_t len) {
    outContent.append(reinterpret_cast<const char*>(data), len);
    return true;
  };
  return runGetSecure(url, username, password, sink) == OK;
}

bool HttpDownloader::fetchUrl(const std::string& url, const DataCallback& onData, const std::string& username,
                              const std::string& password) {
  LOG_DBG("HTTP", "Fetching: %s", url.c_str());
  Sink sink;
  sink.write = onData;
  return runGetSecure(url, username, password, sink) == OK;
}

HttpDownloader::DownloadError HttpDownloader::downloadToFile(const std::string& url, const std::string& destPath,
                                                             ProgressCallback progress, bool* cancelFlag,
                                                             const std::string& username, const std::string& password,
                                                             CancelCallback cancel, const size_t maxBytes,
                                                             const char* heapPhase) {
  LOG_DBG("HTTP", "Downloading: %s -> %s", url.c_str(), destPath.c_str());

  if (Storage.exists(destPath.c_str()) && !Storage.remove(destPath.c_str())) {
    LOG_ERR("HTTP", "Failed to remove existing destination");
    return FILE_ERROR;
  }
  HalFile file;
  if (!Storage.openFileForWrite("HTTP", destPath.c_str(), file)) {
    LOG_ERR("HTTP", "Failed to open file for writing");
    return FILE_ERROR;
  }

  Sink sink;
  sink.progress = std::move(progress);
  sink.cancel = std::move(cancel);
  sink.cancelFlag = cancelFlag;
  sink.maxBytes = maxBytes;
  bool firstBodyLogged = heapPhase == nullptr;
  sink.write = [&file, &firstBodyLogged, heapPhase](const uint8_t* data, size_t len) {
    if (!firstBodyLogged && len > 0) {
      firstBodyLogged = true;  // the phase name is a literal owned by the caller
#if defined(ENABLE_SERIAL_LOG)
      const NetHeadroom headroom = readNetHeadroom();
      LOG_INF("HEAP", "%s-first-body free=%u max=%u maxAlloc=%u", heapPhase, headroom.freeBytes, headroom.maxAllocBytes,
              static_cast<unsigned>(ESP.getMaxAllocHeap()));
#endif
    }
    return file.write(data, len) == len;
  };

  const DownloadError result = runGetSecure(url, username, password, sink);
  // Close before any remove() on the same path; DESTRUCTOR_CLOSES_FILE would
  // otherwise close only after the remove.
  file.close();

  if (result != OK) {
    if (Storage.exists(destPath.c_str()) && !Storage.remove(destPath.c_str())) {
      LOG_ERR("HTTP", "Failed to remove partial download");
    }
    return result;
  }
  if (sink.downloaded == 0) {
    LOG_ERR("HTTP", "no data received");
    if (Storage.exists(destPath.c_str()) && !Storage.remove(destPath.c_str())) {
      LOG_ERR("HTTP", "Failed to remove empty download");
    }
    return HTTP_ERROR;
  }
  LOG_DBG("HTTP", "Downloaded %zu bytes", sink.downloaded);
  return OK;
}
