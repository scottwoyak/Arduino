#pragma once

// Out-of-line definitions for OTAUpdater methods that touch ArduinoWithDisplay. These are
// split out of OTAUpdater.h to break a circular include: ArduinoWithDisplay.h needs
// OTAUpdater's full class definition (to declare/construct its _ota member), while these
// particular methods need ArduinoWithDisplay's full class definition (to call its display
// methods). See OTAUpdater.h and ArduinoWithDisplay.h for the corresponding include order.

#include "DsiAutoReload.h"
#include "OTAUpdater.h"

inline void OTAUpdater::_reportMissingPartitionAndHalt()
{
   constexpr auto MESSAGE = "No OTA download partition found";

   _log(MESSAGE);

#ifdef ARDUINO_DISPLAY_SUPPORTED
   if (_arduino != nullptr)
   {
      _arduino->printInitHeader("OTA Update");
      _arduino->setTextSize(_TEXT_SIZE);
      _arduino->println(MESSAGE, Color::RED);
   }
#endif

   if (_status != nullptr)
   {
      _status->setStatus(Status::FAILED);
   }

   Util::reset(0.0f, MESSAGE);
}

#ifdef ARDUINO_DISPLAY_SUPPORTED
#include "ArduinoWithDisplay.h"
#include "ColorX.h"
#if defined(SOC_MIPI_DSI_SUPPORTED) && SOC_MIPI_DSI_SUPPORTED && !defined(CONFIG_LCD_DSI_ISR_CACHE_SAFE)
#include <lgfx/v1/platforms/esp32p4/Panel_DSI.hpp>
#endif
#endif

inline void OTAUpdater::_onUpdateProgress(int current, int total)
{
   // Feed the task watchdog as chunks arrive so downloads that take longer than the 60s
   // watchdog window keep running as long as progress is being made, and yield so other
   // tasks get a chance to run between chunks.
   esp_task_wdt_reset();
   yield();

#ifdef ARDUINO_DISPLAY_SUPPORTED
   if (_arduino != nullptr)
   {
      uint8_t percent = (total > 0) ? (current * 100 / total) : 0;

      // Always allow the very first (0%) and last (100%) draws through immediately, so
      // the bar reliably shows its start/end state; throttle everything in between by
      // elapsed time (rather than percent change) so the number of draws stays roughly
      // constant regardless of firmware size/download speed.
      uint32_t nowMs = millis();
      if (percent == _lastDrawnPercent)
      {
         return;
      }
      if (percent != 0 && percent != 100 && (nowMs - _lastDrawTimeMs) < _PROGRESS_REDRAW_INTERVAL_MS)
      {
         return;
      }
      _lastDrawTimeMs = nowMs;
      _lastDrawnPercent = percent;

      _arduino->setTextSize(_TEXT_SIZE);
      _arduino->setCursorY(_progressRowY);
      _arduino->printR((float)percent, _percentFormat, Color::VALUE);

      int16_t barWidth = _arduino->width() - 2 * _PROGRESS_BAR_MARGIN;
      int16_t fillWidth = barWidth * percent / 100;
      _arduino->fillRect(_PROGRESS_BAR_MARGIN, _progressBarY, fillWidth, _PROGRESS_BAR_HEIGHT, Color::LIME);

      // Make sure this draw's SPI transaction is fully finished before returning control
      // to _performUpdate(), which then reads/writes the next chunk. _performUpdate() now
      // calls Update.write() (which briefly disables both cores' flash caches) only in
      // between calls to this method, never during one, so this simply guarantees no
      // draw is left half-finished when that happens.
      _arduino->display.waitDisplay();
   }
#endif
}

#ifdef ARDUINO_DISPLAY_SUPPORTED
inline void OTAUpdater::_startProgressStage(const char* label, int16_t rowY)
{
   _lastDrawnPercent = -1;
   _lastDrawTimeMs = 0;

   if (_arduino != nullptr)
   {
      _arduino->setTextSize(_TEXT_SIZE);
      if (rowY >= 0)
      {
         _arduino->setCursor(0, rowY);
      }
      _arduino->print(label, Color::LABEL);
      _progressRowY = _arduino->getCursorY();
      _progressBarY = _progressRowY + _arduino->charH() + _PROGRESS_BAR_MARGIN;
      _arduino->fillRect(
         _PROGRESS_BAR_MARGIN,
         _progressBarY,
         _arduino->width() - 2 * _PROGRESS_BAR_MARGIN,
         _PROGRESS_BAR_HEIGHT,
         Color::DARKGRAY);
      _arduino->display.waitDisplay();
   }
}

inline void OTAUpdater::_clearDisplayIfPresent()
{
   if (_arduino != nullptr)
   {
      _arduino->clearDisplay();
   }
}
#endif

inline void OTAUpdater::_performUpdate()
{
#ifdef ARDUINO_DISPLAY_SUPPORTED
   if (_arduino != nullptr)
   {
      _arduino->printInitHeader("Updating Firmware");
      _startProgressStage("Downloading...");
   }
#endif

   const bool isHttps = _firmwareUrl.rfind("https://", 0) == 0;
   std::unique_ptr<WiFiClient> client;
   if (isHttps)
   {
      std::unique_ptr<WiFiClientSecure> secureClient(new WiFiClientSecure());
      secureClient->setInsecure();

      // Without an explicit timeout, a stalled TCP connect or TLS handshake can block here
      // indefinitely (no bytes ever downloaded, so _onUpdateProgress never even fires) with
      // nothing but silence on Serial and no visible display update -- indistinguishable from
      // a genuine hang. Fail fast instead so a connectivity/handshake problem surfaces as a
      // normal failure result.
      secureClient->setTimeout(_CONNECT_TIMEOUT_MS);
      secureClient->setHandshakeTimeout(_CONNECT_TIMEOUT_MS / 1000);
      client = std::move(secureClient);
   }
   else
   {
      client.reset(new WiFiClient());
      client->setTimeout(_CONNECT_TIMEOUT_MS);
   }

   // httpUpdate.update() drives both the HTTP download and the flash write from inside a
   // single blocking call, so a display redraw triggered by its progress callback can land
   // at the exact moment the flash caches on both cores are disabled for a Update.write()
   // call underneath it - corrupting whatever SPI transaction was mid-flight. Driving the
   // download manually here instead means every Update.write() call (and the brief cache
   // disable it causes) happens at a point we control, strictly *between* display draws,
   // never during one. On boards with enough PSRAM, we buffer the entire download in PSRAM
   // first so flash erases never overlap with WiFi/SDIO traffic or download redraws.
   std::string reason;
   bool ok = false;
   DsiAutoReload dsiHold;

   HTTPClient http;
   http.setFollowRedirects(HTTPC_FORCE_FOLLOW_REDIRECTS);
   http.setTimeout(_CONNECT_TIMEOUT_MS);

   esp_task_wdt_reset();

   if (!http.begin(*client, _firmwareUrl.c_str()))
   {
      reason = "HTTP begin() failed";
   }
   else
   {
      int httpCode = http.GET();
      esp_task_wdt_reset();

      if (httpCode != HTTP_CODE_OK)
      {
         reason = "HTTP GET failed, code: " + std::to_string(httpCode);
      }
      else
      {
         int contentLength = http.getSize();
         if (contentLength <= 0)
         {
            reason = "Invalid content length";
         }
         else
         {
            constexpr size_t CHUNK_SIZE = 4096;
            WiFiClient* stream = http.getStreamPtr();

            // Buffer the full firmware image in PSRAM when there is ample headroom so
            // downloading and flashing run as two completely separate phases.
            std::unique_ptr<uint8_t, decltype(&heap_caps_free)> firmwareBuffer(nullptr, &heap_caps_free);
            if (heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) >=
                static_cast<size_t>(contentLength) + _PSRAM_HEADROOM_BYTES)
            {
               firmwareBuffer.reset(
                  static_cast<uint8_t*>(heap_caps_malloc(contentLength, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)));
            }

            if (firmwareBuffer != nullptr)
            {
               // Phase 1: Download the complete firmware image into PSRAM with no flash writes.
               int downloaded = 0;
               uint32_t lastReadTimeMs = millis();

               while (http.connected() && downloaded < contentLength)
               {
                  size_t available = stream->available();
                  if (available == 0)
                  {
                     if (millis() - lastReadTimeMs >= _STALL_TIMEOUT_MS)
                     {
                        reason = "Download stalled: no data received for " + std::to_string(_STALL_TIMEOUT_MS / 1000) + "s";
                        break;
                     }
                     esp_task_wdt_reset();
                     delay(1);
                     continue;
                  }

                  size_t remaining = static_cast<size_t>(contentLength - downloaded);
                  size_t toRead = std::min(available, std::min(CHUNK_SIZE, remaining));
                  size_t readBytes = stream->readBytes(firmwareBuffer.get() + downloaded, toRead);
                  if (readBytes == 0)
                  {
                     continue;
                  }
                  lastReadTimeMs = millis();
                  downloaded += readBytes;
                  _onUpdateProgress(downloaded, contentLength);
               }

               http.end();
               client.reset();
               esp_task_wdt_reset();

               if (reason.empty() && downloaded != contentLength)
               {
                  reason = "Download incomplete: " + std::to_string(downloaded) + " of " + std::to_string(contentLength) + " bytes";
               }

               // Phase 2: Flash from PSRAM now that WiFi/HTTP download is completely finished.
               if (reason.empty())
               {
                  _log("Installing firmware");

#ifdef ARDUINO_DISPLAY_SUPPORTED
                  if (_arduino != nullptr)
                  {
                     int16_t installRowY = _progressBarY + _PROGRESS_BAR_HEIGHT + _PROGRESS_BAR_MARGIN * 3;
                     int16_t neededBottom =
                        installRowY +
                        _arduino->charH() +
                        _PROGRESS_BAR_MARGIN +
                        _PROGRESS_BAR_HEIGHT +
                        _PROGRESS_BAR_MARGIN * 2 +
                        _arduino->charH();
                     if (neededBottom > _arduino->height())
                     {
                        _arduino->fillRect(
                           0,
                           _progressRowY,
                           _arduino->width(),
                           _progressBarY + _PROGRESS_BAR_HEIGHT - _progressRowY,
                           Color::BLACK);
                        installRowY = _progressRowY;
                     }
                     _startProgressStage("Installing...", installRowY);
                     _onUpdateProgress(0, contentLength);
                  }
#endif

#if defined(ARDUINO_DISPLAY_SUPPORTED) && defined(SOC_MIPI_DSI_SUPPORTED) && SOC_MIPI_DSI_SUPPORTED && !defined(CONFIG_LCD_DSI_ISR_CACHE_SAFE)
                  if (_arduino != nullptr)
                  {
                     lgfx::Panel_Device* panel = _arduino->display.getPanel();
                     if (panel != nullptr &&
                         panel->getBus() != nullptr &&
                         panel->getBus()->busType() == lgfx::bus_type_t::bus_dsi)
                     {
                        lgfx::Panel_DSI* dsiPanel = static_cast<lgfx::Panel_DSI*>(panel);
                        void* fb = dsiPanel->config_detail().buffer;
                        const auto& cfg = dsiPanel->config();
                        size_t bytesPerPixel = (static_cast<uint32_t>(dsiPanel->getWriteDepth()) & lgfx::color_depth_t::bit_mask) >> 3;
                        size_t fbBytes = static_cast<size_t>(cfg.panel_width) * cfg.panel_height * bytesPerPixel;
                        if (fb != nullptr && fbBytes > 0)
                        {
                           int8_t dsiStatus = dsiHold.enable(fb, fbBytes);
                           if (dsiStatus != 0)
                           {
                              _log((std::string("DsiAutoReload::enable failed: ") + std::to_string(dsiStatus)).c_str());
                           }
                        }
                     }
                  }
#endif

                  if (!Update.begin(contentLength))
                  {
                     reason = "Update.begin() failed: " + std::string(Update.errorString());
                  }
                  else
                  {
                     int written = 0;
                     while (written < contentLength)
                     {
                        size_t toWrite = std::min(CHUNK_SIZE, static_cast<size_t>(contentLength - written));
                        if (Update.write(firmwareBuffer.get() + written, toWrite) != toWrite)
                        {
                           reason = "Update.write() failed: " + std::string(Update.errorString());
                           break;
                        }

                        written += toWrite;
                        _onUpdateProgress(written, contentLength);
                     }

                     if (reason.empty())
                     {
                        if (!Update.end(true))
                        {
                           reason = "Update.end() failed: " + std::string(Update.errorString());
                        }
                        else
                        {
                           ok = true;
                        }
                     }
                  }
               }

               firmwareBuffer.reset();
            }
            else if (!Update.begin(contentLength))
            {
               reason = "Update.begin() failed: " + std::string(Update.errorString());
            }
            else
            {
               esp_task_wdt_reset();

               // Allocated on the heap rather than as a stack array: this method's task stack
               // (the default Arduino loop task, sized for typical sketch code) doesn't have
               // enough headroom for a 4KB local array on top of its other locals/call frames,
               // and blows the stack guard the moment this function is entered - before any
               // code in the function body, including the display draw calls, ever runs.
               std::unique_ptr<uint8_t[]> buffer(new uint8_t[CHUNK_SIZE]);
               int written = 0;
               uint32_t lastReadTimeMs = millis();

               while (http.connected() && written < contentLength)
               {
                  size_t available = stream->available();
                  if (available == 0)
                  {
                     if (millis() - lastReadTimeMs >= _STALL_TIMEOUT_MS)
                     {
                        reason = "Download stalled: no data received for " + std::to_string(_STALL_TIMEOUT_MS / 1000) + "s";
                        break;
                     }
                     esp_task_wdt_reset();
                     delay(1);
                     continue;
                  }

                  size_t remaining = static_cast<size_t>(contentLength - written);
                  size_t toRead = std::min(available, std::min(CHUNK_SIZE, remaining));
                  size_t readBytes = stream->readBytes(buffer.get(), toRead);
                  if (readBytes == 0)
                  {
                     continue;
                  }
                  lastReadTimeMs = millis();

                  // Update.write() briefly disables both cores' flash caches while it writes
                  // this chunk. No display drawing happens on either side of this call within
                  // the same loop iteration, so that cache-disable window never overlaps with
                  // an in-flight SPI transaction.
                  if (Update.write(buffer.get(), readBytes) != readBytes)
                  {
                     reason = "Update.write() failed: " + std::string(Update.errorString());
                     break;
                  }

                  written += readBytes;
                  _onUpdateProgress(written, contentLength);
               }

               if (reason.empty())
               {
                  if (written != contentLength)
                  {
                     reason = "Download incomplete: " + std::to_string(written) + " of " + std::to_string(contentLength) + " bytes";
                  }
                  else if (!Update.end(true))
                  {
                     reason = "Update.end() failed: " + std::string(Update.errorString());
                  }
                  else
                  {
                     ok = true;
                  }
               }
            }
         }
      }
      http.end();
   }

   esp_task_wdt_reset();

   if (ok)
   {
      _log("Update succeeded, restarting");
#ifdef ARDUINO_DISPLAY_SUPPORTED
      if (_arduino != nullptr)
      {
         int16_t statusRowY = _progressBarY + _PROGRESS_BAR_HEIGHT + _PROGRESS_BAR_MARGIN * 3;
         _arduino->setTextSize(_TEXT_SIZE);
         _arduino->setCursor(0, statusRowY);
         _arduino->println("Restarting...", Color::LABEL);
         _arduino->display.waitDisplay();
      }
#endif
      if (_handler != nullptr)
      {
         _handler->onUpdateSucceeded(_availableVersion.c_str());
      }
      if (_status != nullptr)
      {
         _status->setStatus(Status::RESTARTING);
      }
      if (Util::onResetting != nullptr)
      {
         Util::onResetting();
      }
      else if (_status != nullptr)
      {
         delay(100);
      }
      ESP.restart();
   }
   else
   {
      if (Update.isRunning())
      {
         Update.abort();
      }
      dsiHold.disable();
      _log((std::string("Update failed: ") + reason).c_str());
#ifdef ARDUINO_DISPLAY_SUPPORTED
      if (_arduino != nullptr)
      {
         int16_t statusRowY = _progressBarY + _PROGRESS_BAR_HEIGHT + _PROGRESS_BAR_MARGIN * 3;
         _arduino->setTextSize(_TEXT_SIZE);
         _arduino->setCursor(0, statusRowY);
         _arduino->println("Update failed", Color::RED);
         _arduino->println(reason.c_str(), Color::RED);
         delay(_RESULT_DELAY_MS);
      }
#endif
      if (_handler != nullptr)
      {
         _handler->onUpdateFailed(_availableVersion.c_str(), reason.c_str());
      }
   }
}
