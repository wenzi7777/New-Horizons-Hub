#include "OtaManager.h"

#include <HTTPClient.h>
#include <NetworkClient.h>
#include <Update.h>
#include <WiFiClientSecure.h>
#include "mbedtls/sha256.h"

#include "Config.h"
#include "JsonUtils.h"
#include "OtaManifest.h"
#include "OtaTls.h"
#include "VersionCompare.h"

namespace nhos {
namespace {
constexpr size_t kOtaChunkSize = 4096;
constexpr uint32_t kOtaDownloadIdleTimeoutMs = 15000;
constexpr uint32_t kOtaDownloadOverallTimeoutMs = 180000;
uint8_t gOtaChunk[kOtaChunkSize];
}

void OtaManager::begin(Storage& storage) {
  storage_ = &storage;
}

UpdateInfo OtaManager::checkUpdate(const String& manifestUrl) {
  UpdateInfo info;
  String payload;
  const String url = manifestUrl.isEmpty() ? String(kDefaultUpdateManifestUrl) : manifestUrl;
  lastManifestUrl_ = url;
  lastAvailable_ = false;
  lastVersion_ = "";
  lastUrl_ = "";
  lastSize_ = 0;
  lastChangelogUrl_ = "";
  lastOperation_ = "check_update";
  lastCurrentFile_ = "";
  lastResult_ = "";
  lastRebootRequired_ = false;
  lastPhase_ = "manifest";
  lastError_ = "";
  if (!fetchManifest(url, payload)) {
    info.error = lastError_;
    lastPhase_ = "error";
    lastResult_ = "error";
    return info;
  }
  if (!parseManifest(payload, info)) {
    if (info.error.isEmpty()) {
      info.error = "manifest_invalid";
    }
    lastError_ = info.error;
    lastPhase_ = "error";
    lastResult_ = "error";
    return info;
  }
  info.available = compareVersion(info.version, kFirmwareVersion) > 0;
  lastAvailable_ = info.available;
  lastVersion_ = info.version;
  lastUrl_ = info.url;
  lastSize_ = info.size;
  lastChangelogUrl_ = info.changelogUrl;
  lastPhase_ = info.available ? "ready" : "current";
  lastResult_ = info.available ? "manifest_ready" : "up_to_date";
  return info;
}

bool OtaManager::applyUpdate(const String& manifestUrl) {
  UpdateInfo info = checkUpdate(manifestUrl);
  if (!info.error.isEmpty() || !info.available) {
    return false;
  }
  return downloadAndApply(info);
}

bool OtaManager::autoApplyIfNewer(const String& manifestUrl) {
  Serial.println(F("auto_ota_check_start"));
  UpdateInfo info = checkUpdate(manifestUrl);
  if (!info.error.isEmpty()) {
    Serial.print(F("auto_ota_error error="));
    Serial.println(info.error);
    return false;
  }
  if (!info.available) {
    Serial.println(F("auto_ota_no_update"));
    return false;
  }
  Serial.print(F("auto_ota_update_available version="));
  Serial.println(info.version);
  bool applied = downloadAndApply(info);
  if (!applied) {
    Serial.print(F("auto_ota_apply_failed error="));
    Serial.println(lastError_);
  }
  return applied;
}

String OtaManager::lastStatusJson() const {
  String out = "{";
  out.reserve(384);
  bool first = true;
  jsonStringField(out, "phase", lastPhase_, first);
  jsonStringField(out, "operation", lastOperation_, first);
  jsonBoolField(out, "available", lastAvailable_, first);
  jsonStringField(out, "version", lastVersion_, first);
  jsonStringField(out, "url", lastUrl_, first);
  jsonUnsignedField(out, "size", static_cast<unsigned long>(lastSize_), first);
  jsonStringField(out, "changelog_url", lastChangelogUrl_, first);
  jsonStringField(out, "manifest_url", lastManifestUrl_, first);
  jsonStringField(out, "current_file", lastCurrentFile_, first);
  jsonStringField(out, "last_result", lastResult_, first);
  jsonStringField(out, "error", lastError_, first);
  jsonBoolField(out, "reboot_required", lastRebootRequired_, first);
  out += "}";
  return out;
}

String OtaManager::lastPhase() const {
  return lastPhase_;
}

String OtaManager::lastError() const {
  return lastError_;
}

bool OtaManager::fetchManifest(const String& url, String& payload) {
  WiFiClientSecure client;
  trustPublicCertificateAuthorities(client);
  HTTPClient http;
  http.setTimeout(8000);
  http.setConnectTimeout(6000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, url)) {
    lastError_ = "manifest_http_begin_failed";
    return false;
  }
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    lastError_ = "manifest_http_" + String(code);
    http.end();
    return false;
  }
  payload = http.getString();
  http.end();
  return true;
}

bool OtaManager::parseManifest(const String& payload, UpdateInfo& out) {
  const String protocol = extractString(payload, "protocol");
  const String model = extractString(payload, "model");
  out.version = extractString(payload, "latest");
  // url / sha256 / size of the "firmware" object, not the first ones in
  // the document: a "factory" block would carry its own (OtaManifest.h).
  long size = 0;
  otaManifestFirmware(payload, out.url, out.sha256, size);
  out.size = static_cast<size_t>(size);
  out.changelogUrl = extractString(payload, "changelog_url");
  if (protocol != kProtocolName) {
    out.error = "protocol_mismatch";
    return false;
  }
  if (model != kHardwareModel && model != kOtaManifestModel) {
    out.error = "model_mismatch";
    return false;
  }
  if (out.version.isEmpty() || out.url.isEmpty() || out.sha256.length() != 64) {
    out.error = "manifest_missing_fields";
    return false;
  }
  return true;
}

bool OtaManager::downloadAndApply(const UpdateInfo& info) {
  WiFiClientSecure client;
  trustPublicCertificateAuthorities(client);
  HTTPClient http;
  http.setTimeout(12000);
  http.setConnectTimeout(12000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  lastOperation_ = "apply_update";
  lastPhase_ = "downloading";
  lastCurrentFile_ = "firmware";
  lastResult_ = "starting";
  lastError_ = "";
  lastRebootRequired_ = true;
  if (!http.begin(client, info.url)) {
    lastError_ = "firmware_http_begin_failed";
    lastPhase_ = "error";
    lastResult_ = "error";
    return false;
  }
  int code = http.GET();
  if (code != HTTP_CODE_OK) {
    lastError_ = "firmware_http_" + String(code);
    lastPhase_ = "error";
    lastResult_ = "error";
    http.end();
    return false;
  }
  const int total = http.getSize();
  if (!Update.begin(total > 0 ? total : UPDATE_SIZE_UNKNOWN)) {
    lastError_ = "update_begin_failed";
    lastPhase_ = "error";
    lastResult_ = "error";
    http.end();
    return false;
  }

  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  mbedtls_sha256_starts(&ctx, 0);

  NetworkClient* stream = http.getStreamPtr();
  size_t written = 0;
  const uint32_t downloadStartedMs = millis();
  uint32_t lastProgressMs = downloadStartedMs;
  while (http.connected()) {
    const uint32_t now = millis();
    if (now - downloadStartedMs > kOtaDownloadOverallTimeoutMs) {
      lastError_ = "firmware_download_overall_timeout";
      lastPhase_ = "error";
      lastResult_ = "error";
      Update.abort();
      mbedtls_sha256_free(&ctx);
      http.end();
      return false;
    }
    size_t available = stream->available();
    if (!available) {
      if (total > 0 && written >= static_cast<size_t>(total)) {
        break;
      }
      if (now - lastProgressMs > kOtaDownloadIdleTimeoutMs) {
        lastError_ = "firmware_download_timeout";
        lastPhase_ = "error";
        lastResult_ = "error";
        Update.abort();
        mbedtls_sha256_free(&ctx);
        http.end();
        return false;
      }
      delay(1);
      continue;
    }
    if (available > kOtaChunkSize) {
      available = kOtaChunkSize;
    }
    int readBytes = stream->readBytes(gOtaChunk, available);
    if (readBytes <= 0) {
      if (now - lastProgressMs > kOtaDownloadIdleTimeoutMs) {
        lastError_ = "firmware_download_timeout";
        lastPhase_ = "error";
        lastResult_ = "error";
        Update.abort();
        mbedtls_sha256_free(&ctx);
        http.end();
        return false;
      }
      continue;
    }
    if (Update.write(gOtaChunk, readBytes) != static_cast<size_t>(readBytes)) {
      lastError_ = "update_write_failed";
      lastPhase_ = "error";
      lastResult_ = "error";
      Update.abort();
      mbedtls_sha256_free(&ctx);
      http.end();
      return false;
    }
    mbedtls_sha256_update(&ctx, gOtaChunk, readBytes);
    written += readBytes;
    lastProgressMs = millis();
  }
  http.end();

  uint8_t digest[32];
  mbedtls_sha256_finish(&ctx, digest);
  mbedtls_sha256_free(&ctx);
  char hex[65];
  for (uint8_t i = 0; i < 32; ++i) {
    snprintf(hex + (i * 2), 3, "%02x", digest[i]);
  }
  hex[64] = '\0';
  if (!info.sha256.equalsIgnoreCase(hex)) {
    lastError_ = "sha256_mismatch";
    lastPhase_ = "error";
    lastResult_ = "error";
    return false;
  }
  if (!Update.end(true) || !Update.isFinished()) {
    lastError_ = "update_end_failed";
    lastPhase_ = "error";
    lastResult_ = "error";
    return false;
  }
  lastPhase_ = "applied";
  lastCurrentFile_ = "";
  lastResult_ = "applied";
  return true;
}

String OtaManager::extractString(const String& source, const char* key) const {
  return jsonExtractString(source, key, "");
}

size_t OtaManager::extractSize(const String& source, const char* key) const {
  long value = 0;
  return jsonExtractInt(source, key, value) && value >= 0 ? static_cast<size_t>(value) : 0;
}

int OtaManager::compareVersion(const String& remote, const String& local) const {
  // Prerelease-aware (VersionCompare.h): a beta must not read as its release.
  return compareVersions(remote.c_str(), local.c_str());
}

}  // namespace nhos
