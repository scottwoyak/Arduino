#pragma once

#include <algorithm>
#include <array>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <time.h>
#include <utility>

#include <Arduino.h>
#include <HTTPClient.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#include <HTTPUpdate.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <esp_task_wdt.h>

#include "Status.h"
#include "Timer.h"
#include "Util.h"

// Display-based methods are only available on boards with a display.
// ARDUINO_DISPLAY_SUPPORTED is defined by ArduinoBoard.h when the target board has one.
#ifdef ARDUINO_DISPLAY_SUPPORTED
#include "Format.h"
class ArduinoWithDisplay;
#endif

///
/// <summary>
/// Receives notification of OTA update lifecycle events (update detected, failed, or
/// succeeded). Provides default (no-op) behavior for each event; sketches that need
/// custom behavior should derive from this class and override only the methods they
/// need. Register the instance via OTAUpdater::setHandler() (or the onUpdateAvailable
/// parameter of ArduinoBase/ArduinoWithDisplay::enableOTA()).
/// </summary>
///
class OTAUpdateEventHandler
{
public:
   virtual ~OTAUpdateEventHandler() = default;

   ///
   /// <summary>
   /// Invoked when a pushed update is requested, just before the update is downloaded
   /// and installed.
   /// </summary>
   /// <param name="newVersion">The newly detected version string.</param>
   ///
   virtual void onUpdateAvailable(const char* newVersion)
   {}

   ///
   /// <summary>
   /// Invoked when a detected update fails to download/install.
   /// </summary>
   /// <param name="newVersion">The version that failed to install.</param>
   /// <param name="reason">The error reported by the underlying HTTP update client.</param>
   ///
   virtual void onUpdateFailed(const char* newVersion, const char* reason)
   {}

   ///
   /// <summary>
   /// Invoked when a pushed update is staged across a restart so the download can run on
   /// a clean boot, just before ESP.restart() is called.
   /// </summary>
   /// <param name="newVersion">The version queued to install on the next boot.</param>
   ///
   virtual void onUpdateRestarting(const char* newVersion)
   {}

   ///
   /// <summary>
   /// Invoked when a detected update downloads and installs successfully, just before
   /// the device restarts to apply it.
   /// </summary>
   /// <param name="newVersion">The version that was successfully installed.</param>
   ///
   virtual void onUpdateSucceeded(const char* newVersion)
   {}

   ///
   /// <summary>
   /// Invoked for diagnostic OTA messages that are otherwise only printed to Serial
   /// (e.g. version check failures, missing OTA partition), so a handler can mirror
   /// them elsewhere (e.g. to a LogServer).
   /// </summary>
   /// <param name="message">The diagnostic message.</param>
   ///
   virtual void onLogMessage(const char* message)
   {}
};

/// <summary>Magic marker confirming RTC-staged OTA metadata was written prior to restart.</summary>
static constexpr uint32_t _OTA_STAGED_MAGIC = 0x574F594FUL;

/// <summary>Maximum length (including NUL terminator) of a staged OTA firmware URL in RTC RAM.</summary>
static constexpr size_t _OTA_STAGED_URL_CAPACITY = 256;

/// <summary>Maximum length (including NUL terminator) of a staged OTA version string in RTC RAM.</summary>
static constexpr size_t _OTA_STAGED_VERSION_CAPACITY = 32;

/// <summary>Maximum length (including NUL terminator) of a staged OTA firmware name in RTC RAM.</summary>
static constexpr size_t _OTA_STAGED_NAME_CAPACITY = 96;

/// <summary>Guards RTC-staged OTA fields against uninitialized memory after power-on/brownout resets.</summary>
RTC_NOINIT_ATTR static uint32_t _ota_stagedMagic;

/// <summary>Firmware download URL staged across a clean restart for OTA installation.</summary>
RTC_NOINIT_ATTR static char _ota_stagedUrl[_OTA_STAGED_URL_CAPACITY];

/// <summary>Firmware version string staged across a clean restart for OTA logging.</summary>
RTC_NOINIT_ATTR static char _ota_stagedVersion[_OTA_STAGED_VERSION_CAPACITY];

/// <summary>Firmware name staged across a clean restart for OTA logging.</summary>
RTC_NOINIT_ATTR static char _ota_stagedName[_OTA_STAGED_NAME_CAPACITY];

///
/// <summary>
/// Adds push-based over-the-air (OTA) firmware update support to a sketch: when an
/// update is requested (e.g. by a Device Server "Update" command carrying a firmware URL),
/// downloads and installs the firmware binary from that URL. Nothing is ever fetched
/// automatically. On display-capable boards, shows the same progress screen used by
/// OTA_Display.ino while the update downloads.
/// </summary>
/// <remarks>
/// Usage:
/// <code>
/// OTAUpdater ota(VERSION, &arduino);
///
/// void loop()
/// {
///    ota.loop();
/// }
/// </code>
/// Call requestUpdate() (e.g. when the Device Server pushes an "Update" command) to start
/// an update; the download itself runs from loop().
/// </remarks>
///
class OTAUpdater
{
private:
   static constexpr uint8_t _HEADER_SIZE = 3;
   static constexpr uint8_t _TEXT_SIZE = 2;
   static constexpr int16_t _PROGRESS_BAR_HEIGHT = 12;
   static constexpr int16_t _PROGRESS_BAR_MARGIN = 4;
   static constexpr uint32_t _RESULT_DELAY_MS = 3000;

   // Minimum time between progress redraws during the download. Throttling by elapsed
   // time (rather than by percent change) keeps the number of draws roughly constant
   // regardless of firmware size or download speed, capping how often the panel is
   // touched - which was found to be the real trigger for display corruption once draws
   // got too frequent, even though each individual draw is already fully serialized
   // against flash writes (see waitDisplay() in _onUpdateProgress()).
   static constexpr uint32_t _PROGRESS_REDRAW_INTERVAL_MS = 300;

   // Timeout for the firmware download's TCP connect and TLS handshake, so a stalled
   // connection fails with a clear error instead of hanging indefinitely.
   static constexpr uint32_t _CONNECT_TIMEOUT_MS = 15000;

   // Maximum time to wait for more data to arrive between chunks while downloading, once
   // the connection is established. If the server stops sending data while keeping the
   // TCP connection open, this fails cleanly before the 60s task watchdog trips.
   static constexpr uint32_t _STALL_TIMEOUT_MS = 15000;

   /// <summary>The OTAUpdater most recently constructed, targeted by requestActiveUpdate().</summary>
   static inline OTAUpdater* _active = nullptr;

   const char* _version;
   std::string _firmwareUrl;

   /// <summary>Name of the firmware being installed, parsed from the push URL (e.g. "Gate_Opener.ADAFRUIT_FEATHER_ESP32S3_TFT").</summary>
   std::string _firmwareName;

   /// <summary>True once an update has been requested and is waiting for loop() to run it.</summary>
   bool _updateRequested = false;

   /// <summary>If true, stage the update in RTC RAM and reboot before downloading so TLS gets a clean heap.</summary>
   bool _restartBeforeUpdate = false;

   /// <summary>Version being installed, as reported by the push request.</summary>
   std::string _availableVersion;

   /// <summary>Optional handler notified (with the newly detected version) once a newer version is found, just before the update is installed.</summary>
   OTAUpdateEventHandler* _handler = nullptr;

   /// <summary>Optional status indicator set to FAILED if no OTA download partition is found.</summary>
   IStatus* _status = nullptr;

#ifdef ARDUINO_DISPLAY_SUPPORTED
   ArduinoWithDisplay* _arduino;
   Format _percentFormat{ "###%", Format::Alignment::RIGHT };
   int16_t _downloadRowY = 0;
   int16_t _progressBarY = 0;

   /// <summary>
   /// Last percentage drawn by _onUpdateProgress(), so repeated callbacks for the same
   /// percentage (which fire far more often than the display needs to redraw) skip the
   /// SPI writes entirely. Set to -1 so the first callback always draws.
   /// </summary>
   int16_t _lastDrawnPercent = -1;

   /// <summary>
   /// millis() timestamp of the last progress redraw, so bursts of chunks arriving faster
   /// than the display/panel can settle between draws are throttled by elapsed time
   /// (see _PROGRESS_REDRAW_INTERVAL_MS) rather than only by percentage change.
   /// </summary>
   uint32_t _lastDrawTimeMs = 0;
#endif

   ///
   /// <summary>
   /// Extracts the firmware name from a download URL of the form
   /// ".../api/firmware/{name}/{version}/download". For any other URL, falls back to the
   /// last path segment (without any query string).
   /// </summary>
   /// <param name="url">The firmware download URL.</param>
   /// <returns>The firmware name.</returns>
   ///
   static std::string _parseFirmwareName(const std::string& url)
   {
      constexpr const char* MARKER = "/api/firmware/";
      size_t start = url.find(MARKER);
      if (start != std::string::npos)
      {
         start += strlen(MARKER);
         size_t end = url.find('/', start);
         return url.substr(start, end == std::string::npos ? std::string::npos : end - start);
      }

      std::string path = url.substr(0, url.find('?'));
      return path.substr(path.rfind('/') + 1);
   }

   ///
   /// <summary>
   /// Extracts the firmware version from a download URL of the form
   /// ".../api/firmware/{name}/{version}/download".
   /// </summary>
   /// <param name="url">The firmware download URL.</param>
   /// <returns>The version, or an empty string if the URL isn't of that form.</returns>
   ///
   static std::string _parseFirmwareVersion(const std::string& url)
   {
      constexpr const char* MARKER = "/api/firmware/";
      size_t nameStart = url.find(MARKER);
      if (nameStart == std::string::npos)
      {
         return "";
      }

      nameStart += strlen(MARKER);
      size_t versionStart = url.find('/', nameStart);
      if (versionStart == std::string::npos)
      {
         return "";
      }

      versionStart++;
      size_t versionEnd = url.find('/', versionStart);
      if (versionEnd == std::string::npos)
      {
         return "";
      }

      return url.substr(versionStart, versionEnd - versionStart);
   }

   ///
   /// <summary>
   /// Checks whether the running firmware has a valid OTA download partition
   /// into (i.e. the partition table defines more than one OTA app slot). Without one,
   /// httpUpdate.update() would fail anyway, so this is checked up front to fail fast
   /// with a clear message instead of a confusing download-time error.
   /// </summary>
   /// <returns>True if an OTA download partition is available.</returns>
   ///
   bool _hasDownloadPartition()
   {
      return esp_ota_get_next_update_partition(nullptr) != nullptr;
   }

   ///
   /// <summary>
   /// Reports a diagnostic OTA message: if a handler is registered, mirrors it via
   /// OTAUpdateEventHandler::onLogMessage() (e.g. so SketchBase/ViewerSketch can send it
   /// to the LogServer, which also echoes to Serial via Logger.log()). Otherwise, prints
   /// directly to Serial so the message isn't lost.
   /// </summary>
   /// <param name="message">The message to print and mirror.</param>
   ///
   void _log(const char* message)
   {
      if (_handler != nullptr)
      {
         _handler->onLogMessage(message);
      }
      else
      {
         Serial.println(message);
      }
   }

   ///
   /// <summary>
   /// Reports that no OTA download partition was found: prints to Serial and, on
   /// display-capable boards, the display, sets the status indicator (if any) to
   /// FAILED, then halts the device.
   /// </summary>
   /// <remarks>This function does not return.</remarks>
   ///
   void _reportMissingPartitionAndHalt();

   ///
   /// <summary>
   /// Called after each chunk is written to flash while the firmware download is in
   /// progress. Feeds the task watchdog, yields the CPU so other tasks get a chance to
   /// run between chunks, and, on display-capable boards, reports progress as a
   /// percentage and a fill bar.
   /// </summary>
   /// <param name="current">Number of bytes downloaded so far.</param>
   /// <param name="total">Total number of bytes to download.</param>
   ///
   void _onUpdateProgress(int current, int total);

   ///
   /// <summary>
   /// Downloads and installs the firmware binary via a manual chunked HTTP read / flash
   /// write loop, showing progress and the final result on the display (if present).
   /// Restarts the device on success. Progress is drawn only between chunk writes, so a
   /// display SPI transaction is never in flight while flash writes (which briefly disable
   /// both cores' flash caches) are happening. Feeds the task watchdog as stages and
   /// chunks complete so slow downloads can take longer than the watchdog window without
   /// resetting, while a true hang still recovers the device.
   /// </summary>
   ///
   void _performUpdate();

#ifdef ARDUINO_DISPLAY_SUPPORTED
   ///
   /// <summary>
   /// Clears the display immediately, if one is present. Used to clear stale content as
   /// soon as an update is detected, rather than leaving it showing through the delay
   /// before _performUpdate() gets around to its own clear.
   /// </summary>
   ///
   void _clearDisplayIfPresent();
#endif

public:
public:
   ///
   /// <summary>
   /// Constructs an OTAUpdater, without a display (serial-only boards). Firmware is never
   /// fetched automatically; an update is only installed after requestUpdate() is called
   /// (e.g. when the Device Server pushes an "Update" command).
   /// </summary>
   /// <param name="version">This sketch's own version string (e.g. "v1.0").</param>
   ///
   OTAUpdater(const char* version)
	  : _version(version)
   {
	  _active = this;
   }

#ifdef ARDUINO_DISPLAY_SUPPORTED
   ///
   /// <summary>
   /// Constructs an OTAUpdater that shows download progress on the given display.
   /// </summary>
   /// <param name="version">This sketch's own version string (e.g. "v1.0").</param>
   /// <param name="arduino">Display to show progress and results on while updating.</param>
   ///
   OTAUpdater(const char* version, ArduinoWithDisplay* arduino)
	  : _version(version), _arduino(arduino)
   {
	  _active = this;
   }
#endif

   ///
   /// <summary>
   /// Registers a handler notified when a pushed update starts, fails, or succeeds.
   /// </summary>
   /// <param name="handler">Handler to notify.</param>
   ///
   void setHandler(OTAUpdateEventHandler* handler)
   {
	  _handler = handler;
   }

	///
	/// <summary>
	/// Registers a status indicator to set to FAILED if no OTA download partition is found.
	/// </summary>
	/// <param name="status">Status indicator to update.</param>
	///
	void setStatus(IStatus* status)
	{
		_status = status;
	}

	///
	/// <summary>
	/// Configures whether loop() should stage requested updates into RTC memory and reboot
	/// into a minimal OTA-only boot before downloading, rather than downloading in-place.
	/// </summary>
	/// <param name="restartBeforeUpdate">True to stage updates across a clean restart.</param>
	///
	void setRestartBeforeUpdate(bool restartBeforeUpdate)
	{
		_restartBeforeUpdate = restartBeforeUpdate;
	}

	///
	/// <summary>
	/// Returns whether a firmware update was staged in RTC memory prior to this restart.
	/// Returns false on power-on/brownout resets where RTC memory contents are uninitialized.
	/// </summary>
	/// <returns>True if a valid staged OTA update is pending for this boot.</returns>
	///
	static bool hasStagedUpdate()
	{
		return !Util::isPowerLossResetReason() &&
			_ota_stagedMagic == _OTA_STAGED_MAGIC &&
			_ota_stagedUrl[0] != '\0';
	}

	///
	/// <summary>
	/// Clears any staged OTA update stored in RTC memory.
	/// </summary>
	///
	static void clearStagedUpdate()
	{
		_ota_stagedMagic = 0;
		_ota_stagedUrl[0] = '\0';
		_ota_stagedVersion[0] = '\0';
		_ota_stagedName[0] = '\0';
	}

	///
	/// <summary>
	/// Stores a firmware update request in RTC memory so it survives a clean ESP.restart()
	/// and can be executed early in the next boot before sketch initialization runs.
	/// </summary>
	/// <param name="url">URL of the firmware binary to download.</param>
	/// <param name="version">Optional version string for logging.</param>
	/// <param name="name">Optional firmware name for logging.</param>
	/// <returns>True if the update metadata fit in RTC memory and was staged; otherwise false.</returns>
	///
	static bool stageUpdate(const char* url, const char* version = nullptr, const char* name = nullptr)
	{
		if (url == nullptr || *url == '\0')
		{
			return false;
		}

		size_t urlLen = strlen(url);
		if (urlLen >= _OTA_STAGED_URL_CAPACITY)
		{
			return false;
		}

		memcpy(_ota_stagedUrl, url, urlLen + 1);

		if (version != nullptr && *version != '\0')
		{
			strncpy(_ota_stagedVersion, version, _OTA_STAGED_VERSION_CAPACITY - 1);
			_ota_stagedVersion[_OTA_STAGED_VERSION_CAPACITY - 1] = '\0';
		}
		else
		{
			_ota_stagedVersion[0] = '\0';
		}

		if (name != nullptr && *name != '\0')
		{
			strncpy(_ota_stagedName, name, _OTA_STAGED_NAME_CAPACITY - 1);
			_ota_stagedName[_OTA_STAGED_NAME_CAPACITY - 1] = '\0';
		}
		else
		{
			_ota_stagedName[0] = '\0';
		}

		_ota_stagedMagic = _OTA_STAGED_MAGIC;
		return true;
	}

	///
	/// <summary>
	/// Retrieves and immediately clears any staged OTA update stored in RTC memory.
	/// Clearing before starting WiFi/download guarantees a crash or power loss cannot
	/// cause a boot loop.
	/// </summary>
	/// <param name="url">Receives the staged firmware download URL.</param>
	/// <param name="version">Receives the staged firmware version (may be empty).</param>
	/// <param name="name">Receives the staged firmware name (may be empty).</param>
	/// <returns>True if a staged update was present and retrieved; otherwise false.</returns>
	///
	static bool takeStagedUpdate(std::string& url, std::string& version, std::string& name)
	{
		if (!hasStagedUpdate())
		{
			clearStagedUpdate();
			return false;
		}

		_ota_stagedUrl[_OTA_STAGED_URL_CAPACITY - 1] = '\0';
		_ota_stagedVersion[_OTA_STAGED_VERSION_CAPACITY - 1] = '\0';
		_ota_stagedName[_OTA_STAGED_NAME_CAPACITY - 1] = '\0';

		url = _ota_stagedUrl;
		version = _ota_stagedVersion;
		name = _ota_stagedName;

		clearStagedUpdate();
		return !url.empty();
	}

	///
	/// <summary>
	/// Optional callback invoked with a state label ("UPDATING", "RUNNING") as an update starts or fails,
	/// so the state can be reported (e.g. to the DeviceServer) even without a status indicator.
	/// </summary>
	///
	static inline void (*onState)(const char*) = nullptr;

	///
	/// <summary>
	/// Requests an update on the active OTAUpdater (the most recently constructed one).
	/// Does nothing if no OTAUpdater exists. Safe to call from a message callback; the
	/// download itself is deferred to loop().
	/// </summary>
	/// <param name="url">URL of the firmware binary to download.</param>
	/// <param name="version">Version being pushed, used for logging (may be nullptr).</param>
	/// <param name="name">Firmware name being pushed (may be nullptr).</param>
	///
	static void requestActiveUpdate(const char* url, const char* version = nullptr, const char* name = nullptr)
	{
		if (_active != nullptr)
		{
			_active->requestUpdate(url, version, name);
		}
	}

	///
	/// <summary>
	/// Requests an update on the active OTAUpdater (the most recently constructed one).
	/// </summary>
	/// <param name="url">URL of the firmware binary to download.</param>
	/// <param name="version">Version being pushed, used for logging (may be nullptr).</param>
	/// <param name="name">Firmware name being pushed (may be nullptr).</param>
	///
	static void requestActiveUpdate(const std::string& url, const char* version = nullptr, const char* name = nullptr)
	{
		requestActiveUpdate(url.c_str(), version, name);
	}

	///
	/// <summary>
	/// Requests that the firmware at the given URL be downloaded and installed. The
	/// download is deferred until the next loop() call.
	/// </summary>
	/// <param name="url">URL of the firmware binary to download.</param>
	/// <param name="version">Version being pushed, used for logging (may be nullptr).</param>
	/// <param name="name">Firmware name being pushed (may be nullptr).</param>
	///
	void requestUpdate(const char* url, const char* version = nullptr, const char* name = nullptr)
	{
		_firmwareUrl = url;
		_firmwareName = (name != nullptr && *name != '\0') ? name : _parseFirmwareName(_firmwareUrl);
		_availableVersion = (version != nullptr && *version != '\0') ? version : _parseFirmwareVersion(_firmwareUrl);
		if (_availableVersion.empty())
		{
			_availableVersion = "pushed firmware";
		}
		_updateRequested = true;
		if (_status != nullptr)
		{
			_status->setStatus(Status::UPDATING);
		}
		if (onState != nullptr)
		{
			onState("UPDATING");
		}
	}

	///
	/// <summary>
	/// Call every loop() iteration. Downloads and installs the firmware if an update was
	/// requested via requestUpdate(), restarting the device on success. Halts the device
	/// if the running firmware has no OTA download partition to update into.
	/// </summary>
	///
	void loop()
	{
		if (!_updateRequested)
		{
			return;
		}
		_updateRequested = false;

		if (!_hasDownloadPartition())
		{
			_reportMissingPartitionAndHalt();
		}

		if (_restartBeforeUpdate && stageUpdate(_firmwareUrl.c_str(), _availableVersion.c_str(), _firmwareName.c_str()))
		{
			_log((std::string("Restarting to update firmware to ") + _availableVersion).c_str());
			if (_handler != nullptr)
			{
				_handler->onUpdateRestarting(_availableVersion.c_str());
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

		if (_handler != nullptr)
		{
			_handler->onUpdateAvailable(_availableVersion.c_str());
		}

		_log((std::string("Updating firmware to ") + _availableVersion).c_str());
		_log("Downloading firmware");

#ifdef ARDUINO_DISPLAY_SUPPORTED
		_clearDisplayIfPresent();
#endif

		if (_status != nullptr)
		{
			_status->setStatus(Status::UPDATING);
		}

		_performUpdate();

		// Only reached if the update failed (ESP.restart() is called directly on success).
		if (_status != nullptr)
		{
			_status->setStatus(Status::RUNNING);
		}
		if (onState != nullptr)
		{
			onState("RUNNING");
		}
	}
};

// On non-display boards, ArduinoWithDisplay is never referenced, so the out-of-line
// method bodies can be included right here. On display-capable boards, ArduinoWithDisplay.h
// includes OTAUpdaterImpl.h itself, once its own class definition is complete, since
// those method bodies need ArduinoWithDisplay to be a complete type.
#ifndef ARDUINO_DISPLAY_SUPPORTED
#include "OTAUpdaterImpl.h"
#endif
