#pragma once

#include <sdkconfig.h>

#include "ArduinoBase.h"

#if defined(CONFIG_ESP_HOSTED_ENABLED) && CONFIG_ESP_HOSTED_ENABLED

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <esp32-hal-hosted.h>
#include <esp_heap_caps.h>

#include "ColorX.h"
#include "Logger.h"
#include "Util.h"

#endif

///
/// <summary>
/// Automatically updates an ESP-Hosted Wi-Fi co-processor (such as the ESP32-C6 on
/// ESP32-P4 boards) on boot when the co-processor firmware is older than the host
/// ESP-Hosted version bundled with arduino-esp32.
/// </summary>
/// <remarks>
/// Downloads the matching Espressif-hosted co-processor binary into PSRAM first, closes
/// the HTTPS connection, and then flashes the co-processor over the internal SDIO link
/// before restarting. If the download or flash fails for any reason (e.g. offline
/// internet or an unsupported legacy factory image), logs a warning and returns cleanly
/// so the sketch continues booting normally. Compiles to a no-op on boards without
/// CONFIG_ESP_HOSTED_ENABLED.
/// </remarks>
///
class HostedFirmwareUpdater
{
private:
#if defined(CONFIG_ESP_HOSTED_ENABLED) && CONFIG_ESP_HOSTED_ENABLED
   static constexpr uint32_t CONNECT_TIMEOUT_MS = 15000;
   static constexpr uint32_t STALL_TIMEOUT_MS = 15000;
   static constexpr uint32_t PROGRESS_REDRAW_INTERVAL_MS = 300;
   static constexpr size_t DOWNLOAD_CHUNK_SIZE = 4096;
   static constexpr size_t WRITE_CHUNK_SIZE = 2048;
   static constexpr size_t PSRAM_HEADROOM_BYTES = 512 * 1024;

   static void _updateDisplayProgress(
      ArduinoBase* arduino,
      const char* stagePrefix,
      int current,
      int total,
      int16_t& lastDrawnPercent,
      uint32_t& lastDrawTimeMs)
   {
      if (arduino == nullptr)
      {
         return;
      }

      uint8_t percent = (total > 0) ? static_cast<uint8_t>(static_cast<int64_t>(current) * 100 / total) : 0;
      uint32_t nowMs = millis();
      if (percent == lastDrawnPercent)
      {
         return;
      }
      if (percent != 0 && percent != 100 && (nowMs - lastDrawTimeMs) < PROGRESS_REDRAW_INTERVAL_MS)
      {
         return;
      }

      lastDrawTimeMs = nowMs;
      lastDrawnPercent = percent;

      std::string text = std::string(stagePrefix) + " " + std::to_string(percent) + "%";
      arduino->printDisplayInitValue(text.c_str());
   }
#endif

public:
   ///
   /// <summary>
   /// Checks whether the ESP-Hosted co-processor needs a firmware update and, if so,
   /// downloads the matching image into PSRAM, flashes it over SDIO, and restarts the
   /// device. Safe to call during setup() after Wi-Fi (and optionally DeviceServerClient)
   /// is connected. Does not return on a successful update; returns false if no update
   /// was needed or if the update could not be completed.
   /// </summary>
   /// <param name="arduino">Optional board wrapper used to show boot-screen status progress.</param>
   /// <returns>True only if an update completed (the device restarts before returning); false otherwise.</returns>
   ///
   static bool updateIfNeeded(ArduinoBase* arduino = nullptr)
   {
#if defined(CONFIG_ESP_HOSTED_ENABLED) && CONFIG_ESP_HOSTED_ENABLED
      if (WiFi.status() != WL_CONNECTED || !hostedIsInitialized() || !hostedHasUpdate())
      {
         return false;
      }

      Util::setSetupStep("WiFi FW... ");

      uint32_t hostMajor = 0;
      uint32_t hostMinor = 0;
      uint32_t hostPatch = 0;
      hostedGetHostVersion(&hostMajor, &hostMinor, &hostPatch);
      std::string hostVersion =
         std::to_string(hostMajor) + "." + std::to_string(hostMinor) + "." + std::to_string(hostPatch);

      const char* updateUrl = hostedGetUpdateURL();
      Logger.log("Updating Wi-Fi co-processor to " + hostVersion + " from " + updateUrl);

      if (arduino != nullptr)
      {
         arduino->printDisplayInitLabel("WiFi FW... ");
         arduino->printDisplayInitValue("Downloading...");
      }

      std::string reason;
      int contentLength = 0;
      std::unique_ptr<uint8_t, decltype(&heap_caps_free)> firmwareBuffer(nullptr, &heap_caps_free);

      // Phase 1: Download the complete co-processor firmware image into PSRAM so no
      // network traffic competes with SDIO flash writes and partial downloads never touch
      // the co-processor.
      {
         WiFiClientSecure client;
         client.setInsecure();
         client.setTimeout(CONNECT_TIMEOUT_MS);
         client.setHandshakeTimeout(CONNECT_TIMEOUT_MS / 1000);

         HTTPClient http;
         http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
         http.setTimeout(CONNECT_TIMEOUT_MS);

         Util::feedSetupWatchdog();

         if (!http.begin(client, updateUrl))
         {
            reason = "HTTP begin() failed";
         }
         else
         {
            int httpCode = http.GET();
            Util::feedSetupWatchdog();

            if (httpCode != HTTP_CODE_OK)
            {
               reason = "HTTP GET failed, code: " + std::to_string(httpCode);
            }
            else
            {
               contentLength = http.getSize();
               if (contentLength <= 0)
               {
                  reason = "Invalid content length";
               }
               else if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) <
                        static_cast<size_t>(contentLength) + PSRAM_HEADROOM_BYTES)
               {
                  reason = "Insufficient PSRAM for co-processor firmware buffer";
               }
               else
               {
                  firmwareBuffer.reset(
                     static_cast<uint8_t*>(heap_caps_malloc(contentLength, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
                  if (firmwareBuffer == nullptr)
                  {
                     reason = "PSRAM allocation failed";
                  }
               }

               if (reason.empty())
               {
                  WiFiClient* stream = http.getStreamPtr();
                  int downloaded = 0;
                  uint32_t lastReadTimeMs = millis();
                  int16_t lastDrawnPercent = -1;
                  uint32_t lastDrawTimeMs = 0;

                  while (http.connected() && downloaded < contentLength)
                  {
                     size_t available = stream->available();
                     if (available == 0)
                     {
                        if (millis() - lastReadTimeMs >= STALL_TIMEOUT_MS)
                        {
                           reason = "Download stalled: no data received for " + std::to_string(STALL_TIMEOUT_MS / 1000) + "s";
                           break;
                        }
                        Util::feedSetupWatchdog();
                        delay(1);
                        continue;
                     }

                     size_t remaining = static_cast<size_t>(contentLength - downloaded);
                     size_t toRead = std::min(available, std::min(DOWNLOAD_CHUNK_SIZE, remaining));
                     size_t readBytes = stream->readBytes(firmwareBuffer.get() + downloaded, toRead);
                     if (readBytes == 0)
                     {
                        continue;
                     }

                     lastReadTimeMs = millis();
                     downloaded += readBytes;
                     Util::feedSetupWatchdog();
                     yield();
                     _updateDisplayProgress(arduino, "DL", downloaded, contentLength, lastDrawnPercent, lastDrawTimeMs);
                  }

                  if (reason.empty() && downloaded != contentLength)
                  {
                     reason = "Download incomplete: " + std::to_string(downloaded) + " of " + std::to_string(contentLength) + " bytes";
                  }
               }
            }

            http.end();
         }
      }

      // Phase 2: Push the buffered image to the co-processor over SDIO.
      if (reason.empty())
      {
         if (arduino != nullptr)
         {
            arduino->printDisplayInitValue("Installing...");
         }

         Util::feedSetupWatchdog();
         if (!hostedBeginUpdate())
         {
            reason = "hostedBeginUpdate() failed";
         }
         else
         {
            int written = 0;
            int16_t lastDrawnPercent = -1;
            uint32_t lastDrawTimeMs = 0;

            while (written < contentLength)
            {
               size_t toWrite = std::min(WRITE_CHUNK_SIZE, static_cast<size_t>(contentLength - written));
               if (!hostedWriteUpdate(firmwareBuffer.get() + written, static_cast<uint32_t>(toWrite)))
               {
                  reason = "hostedWriteUpdate() failed";
                  break;
               }

               written += toWrite;
               Util::feedSetupWatchdog();
               yield();
               _updateDisplayProgress(arduino, "Install", written, contentLength, lastDrawnPercent, lastDrawTimeMs);
            }

            if (reason.empty() && !hostedEndUpdate())
            {
               reason = "hostedEndUpdate() failed";
            }
         }
      }

      firmwareBuffer.reset();

      if (reason.empty())
      {
         if (arduino != nullptr)
         {
            arduino->printDisplayInitValue("OK");
         }

         // Log and flush to the Device Hub BEFORE activating, because hostedActivateUpdate()
         // immediately reboots the co-processor and drops Wi-Fi.
         Logger.log("Wi-Fi co-processor updated to " + hostVersion + ", restarting");
         if (Util::onResetting != nullptr)
         {
            Util::onResetting();
         }
         else
         {
            delay(100);
         }

         hostedActivateUpdate();

         // Clear the in-setup flag so the post-update restart is not classified as a
         // startup failure on the next boot.
         Util::completeSetupWatchdog();
         ESP.restart();
         return true;
      }

      Logger.log("Wi-Fi co-processor update skipped: " + reason, LogSeverity::WARN);
      if (arduino != nullptr)
      {
         arduino->printDisplayInitValue("FAILED", Color::YELLOW);
      }
      return false;
#else
      (void)arduino;
      return false;
#endif
   }
};
