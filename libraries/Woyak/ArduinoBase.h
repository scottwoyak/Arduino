#pragma once

#include <functional>
#include <string>
#include <vector>
#include <Arduino.h>

#include "ColorX.h"
#include "IPrinter.h"
#include "Logger.h"
#include "OTAUpdater.h"
#include "Rebooter.h"
#include "Status.h"
#include "TimeSync.h"
#include "Timer.h"
#include "Util.h"
#include "WiFiX.h"

///
/// <summary>
/// Maximum time to block waiting for an async client/service connection (e.g. a
/// telemetry WebSocket or the LogServer) to finish starting, via
/// ArduinoBase::waitForClient(). Prevents an unreachable server from hanging setup()
/// forever; if this expires, the sketch proceeds anyway rather than blocking longer.
/// </summary>
///
constexpr unsigned long CLIENT_CONNECT_TIMEOUT_MS = 15000UL;

///
/// <summary>
/// Base class for Arduino platforms. print()/println()/printlnR() are no-ops by default;
/// display-capable boards (see ArduinoWithDisplay) override them to render to the display.
/// printInitHeader() and printlnInitStatus() additionally echo their status text directly
/// to Serial (see their docs below), so init-time output is visible regardless of whether
/// the board has a display; other helpers (initWifi(), initSensor(), initClient()) render
/// through print()/println()/printlnR() only and rely on the sketch to also invoke
/// printlnInitStatus() where Serial visibility is needed.
/// </summary>
///
class ArduinoBase : public IPrinter
{
private:
   /// <summary>WiFi connection manager, created on first initWifi() call.</summary>
   WiFiX* _wifiX = nullptr;

   /// <summary>Scheduled daily reboot handler; self-driving via an internal timer once begin() is called.</summary>
   Rebooter _rebooter;

   /// <summary>How often to retry a failed time sync (see ensureWiFiConnected()).</summary>
   static constexpr float TIME_SYNC_RETRY_INTERVAL_M = 5.0f;

   /// <summary>True if initWifi() was asked to sync time, so a failed sync gets retried.</summary>
   bool _retryTimeSync = false;

   TimerSecs _timeSyncRetryTimer = TimerSecs(TIME_SYNC_RETRY_INTERVAL_M * 60.0f);

protected:
   /// <summary>OTA firmware update handler; only created after enableOTA() is called.</summary>
   OTAUpdater* _ota = nullptr;

   ///
   /// <summary>
   /// Default OTA event handler installed by enableOTA(). Forwards each event to the
   /// sketch's own handler, if one was supplied (e.g. SketchBase, which logs the update).
   /// </summary>
   ///
   class _OTALoggingHandler : public OTAUpdateEventHandler
   {
   public:
      /// <summary>The sketch's own handler, notified after this handler logs the event.</summary>
      OTAUpdateEventHandler* next = nullptr;

      void onUpdateAvailable(const char* newVersion) override
      {
         if (next != nullptr)
         {
            next->onUpdateAvailable(newVersion);
         }
      }

      void onUpdateFailed(const char* newVersion, const char* reason) override
      {
         if (next != nullptr)
         {
            next->onUpdateFailed(newVersion, reason);
         }
      }

      void onUpdateRestarting(const char* newVersion) override
      {
         if (next != nullptr)
         {
            next->onUpdateRestarting(newVersion);
         }
      }

      void onUpdateSucceeded(const char* newVersion) override
      {
         if (next != nullptr)
         {
            next->onUpdateSucceeded(newVersion);
         }
      }

      void onLogMessage(const char* message) override
      {
         if (next != nullptr)
         {
            next->onLogMessage(message);
         }
      }
   };

   /// <summary>Installed as the OTAUpdater's handler by enableOTA(); see _OTALoggingHandler.</summary>
   _OTALoggingHandler _otaLoggingHandler;

public:
   ///
   /// <summary>
   /// Initialize the Arduino platform.
   /// </summary>
   ///
   virtual void begin() = 0;

   ///
   /// <summary>
   /// Redraws/updates any board-owned status indicators that must be driven from the
   /// main thread on every loop() iteration (e.g. a display-drawn virtual NeoPixel,
   /// whose blink/flash timing can't safely run from a background task since it shares
   /// the display with the sketch's own drawing). No-op by default; boards with such an
   /// indicator override this. Call once per iteration from the sketch's loop() (or via
   /// ViewerSketch::loop()/SketchBase::loop(), which call it for you).
   /// </summary>
   ///
   virtual void updateStatusIndicators()
   {
   }

public:

   ///
   /// <summary>
   /// No-op default; ArduinoWithDisplay overrides this to render to the display.
   /// </summary>
   /// <param name="str">The text to print.</param>
   /// <param name="textColor">Ignored; present only for IPrinter compatibility.</param>
   /// <param name="backgroundColor">Ignored; present only for IPrinter compatibility.</param>
   ///
   void print(const char* str, Color textColor = Color::WHITE, Color backgroundColor = Color::BLACK) override
   {
   }

   ///
   /// <summary>
   /// No-op default; ArduinoWithDisplay overrides this to render to the display.
   /// </summary>
   /// <param name="str">The text to print (default: empty, i.e. just a newline).</param>
   /// <param name="textColor">Ignored; present only for IPrinter compatibility.</param>
   /// <param name="backgroundColor">Ignored; present only for IPrinter compatibility.</param>
   ///
   void println(const char* str, Color textColor = Color::WHITE, Color backgroundColor = Color::BLACK) override
   {
   }

   ///
   /// <summary>
   /// Prints a newline with no text.
   /// </summary>
   ///
   void println()
   {
      println("");
   }

   ///
   /// <summary>
   /// No-op default; ArduinoWithDisplay overrides this to render to the display.
   /// </summary>
   /// <param name="str">The text to print.</param>
   /// <param name="textColor">Ignored; present only for IPrinter compatibility.</param>
   /// <param name="backgroundColor">Ignored; present only for IPrinter compatibility.</param>
   ///
   void printlnR(const char* str, Color textColor = Color::WHITE, Color backgroundColor = Color::BLACK) override
   {
   }

   ///
   /// <summary>
   /// Prints a header line (e.g. "Initializing" or "Updating Firmware") to the display on
   /// display-capable boards (see ArduinoWithDisplay::printInitHeader). Callers that also
   /// want Serial output should log the same text (e.g. via SketchBase's _printAndLog()),
   /// which echoes to Serial itself.
   /// </summary>
   /// <param name="str">The header text to print.</param>
   /// <param name="textColor">The text color.</param>
   ///
   void printInitHeader(const char* str, Color textColor = Color::HEADING) override
   {
      println(str, textColor);
   }

   ///
   /// <summary>
   /// Prints an "Initializing" header. Convenience wrapper for printInitHeader(), used at the
   /// start of setup() to standardize the initialization sequence across sketches.
   /// </summary>
   /// <param name="str">The header text to print.</param>
   ///
   void beginInit(const char* str = "Initializing")
   {
      printInitHeader(str);
   }

   ///
   /// <summary>
   /// Prints a one-off status line (e.g. "Gate opened") to the display on display-capable
   /// boards, and logs the same text to the LogServer (which also echoes it to Serial); see
   /// Logger.log(). Unlike printInitHeader(), does not clear the display or resize text.
   /// Overriding boards only need to implement the display-drawing half via
   /// _printlnInitStatusDisplay().
   /// </summary>
   /// <param name="str">The status text to print and log.</param>
   /// <param name="textColor">The text color (ignored on serial-only implementations).</param>
   ///
   void printlnInitStatus(const char* str, Color textColor = Color::WHITE)
   {
      _printlnInitStatusDisplay(str, textColor);
      Logger.log(str);
   }

   ///
   /// <summary>
   /// Prints a one-off status line to the display on display-capable boards, and logs a
   /// separate (typically more detailed) string to the LogServer (which also echoes it
   /// to Serial); see Logger.log(). Useful when the display should show a brief summary
   /// (e.g. "OK") while the full detail is still captured in the log.
   /// </summary>
   /// <param name="displayStr">The status text to print to the display.</param>
   /// <param name="logStr">The status text to log.</param>
   /// <param name="textColor">The text color (ignored on serial-only implementations).</param>
   ///
   void printlnInitStatus(const char* displayStr, const char* logStr, Color textColor)
   {
      _printlnInitStatusDisplay(displayStr, textColor);
      Logger.log(logStr);
   }

   ///
   /// <summary>
   /// Prints a one-off "label: value" status line (e.g. "Sketch...   Gate_Viewer, v1.0")
   /// to the display on display-capable boards, and logs the same combined text to the
   /// LogServer (which also echoes it to Serial); see Logger.logPartial()/log(). Same
   /// right-aligned layout as println(label, value).
   /// </summary>
   /// <param name="label">The label text to print and log (e.g. "Sketch...").</param>
   /// <param name="value">The value text to print and log right after the label.</param>
   ///
   void printlnInitStatus(const char* label, const char* value)
   {
      printInitLabel(label);
      printInitValue(value);

      Logger.logPartial(label);
      Logger.log(value);
   }

   ///
   /// <summary>
   /// Overload of printlnInitStatus(const char* label, const char* value) accepting a
   /// std::string value so callers don't need to call .c_str() themselves.
   /// </summary>
   /// <param name="label">The label text to print and log.</param>
   /// <param name="value">The value text to print and log right after the label.</param>
   ///
   void printlnInitStatus(const char* label, const std::string& value)
   {
      printlnInitStatus(label, value.c_str());
   }

   ///
   /// <summary>
   /// Indicates whether a "label value" status line fits within the width of the display.
   /// Always true by default (serial-only boards); ArduinoWithDisplay overrides this to
   /// measure the text against the display width.
   /// </summary>
   /// <param name="label">The label text.</param>
   /// <param name="value">The value text.</param>
   /// <returns>True if the label and value fit on one display row; otherwise false.</returns>
   ///
   virtual bool fitsOnDisplay(const char* label, const char* value)
   {
      return true;
   }

   ///
   /// <summary>
   /// Variant of printlnInitStatus(label, value) that prints a (typically abbreviated)
   /// value to the display while logging the full value, for values that may not fit on
   /// the display.
   /// </summary>
   /// <param name="label">The label text to print and log.</param>
   /// <param name="displayValue">The value text to print to the display.</param>
   /// <param name="logValue">The value text to log.</param>
   ///
   void printlnInitStatus(const char* label, const char* displayValue, const char* logValue)
   {
      printInitLabel(label);
      printInitValue(displayValue);

      Logger.logPartial(label);
      Logger.log(logValue);
   }

public:
   ///
   /// <summary>
   /// Starts an initialization line by printing its label; the result is supplied later via
   /// printInitValue(). Prints inline on serial-only boards; ArduinoWithDisplay overrides this
   /// to use a scrolling InitializingDisplay.
   /// </summary>
   /// <param name="label">The label text.</param>
   /// <param name="color">The label color.</param>
   ///
   virtual void printInitLabel(const char* label, Color color = Color::LABEL)
   {
      Util::setSetupStep(label);
      print(label, color);
   }

   ///
   /// <summary>
   /// Completes the line started by printInitLabel() with a right-aligned result.
   /// </summary>
   /// <param name="value">The result text.</param>
   /// <param name="color">The result color.</param>
   ///
   virtual void printInitValue(const char* value, Color color = Color::VALUE)
   {
      Util::feedSetupWatchdog();
      printlnR(value, color);
   }

   ///
   /// <summary>
   /// Starts an initialization line on the display only (without printing to Serial);
   /// used when the caller is about to block on a Serial prompt and wants the display to
   /// show a status indicator (e.g. "Waiting for Serial") while Serial shows the interactive
   /// prompt itself.
   /// </summary>
   /// <param name="label">The label text.</param>
   /// <param name="color">The label color.</param>
   ///
   virtual void printDisplayInitLabel(const char* label, Color color = Color::LABEL)
   {
      (void)label;
      (void)color;
   }

   ///
   /// <summary>
   /// Updates the right-aligned result on the display only (without printing to Serial) for
   /// the most recently added display init line. Can be called multiple times on the same
   /// line (e.g. to show "Waiting for Serial" while blocking and then replace it with the
   /// resolved value once entered).
   /// </summary>
   /// <param name="value">The result text.</param>
   /// <param name="color">The result color.</param>
   ///
   virtual void printDisplayInitValue(const char* value, Color color = Color::VALUE)
   {
      (void)value;
      (void)color;
   }

protected:
   ///
   /// <summary>
   /// Display-drawing hook for printlnInitStatus();
   /// ArduinoWithDisplay overrides this to render the status line to the display.
   /// </summary>
   /// <param name="str">The status text to print.</param>
   /// <param name="textColor">The text color.</param>
   ///
   virtual void _printlnInitStatusDisplay(const char* str, Color textColor)
   {
   }

public:

   ///
   /// <summary>
   /// Prints a "label: value" line, e.g. "Location: Studio", to Serial and, on display-
   /// capable boards, the display as well.
   /// </summary>
   /// <param name="label">The label text to print (e.g. "Location: ").</param>
   /// <param name="value">The value text to print right after the label.</param>
   ///
   void println(const char* label, const char* value)
   {
      print(label, Color::LABEL);
      printlnR(value, Color::VALUE);
   }

   ///
   /// <summary>
   /// Prints a "label: value" line for a numeric value, e.g. "Address: 68", to Serial and,
   /// on display-capable boards, the display as well.
   /// </summary>
   /// <param name="label">The label text to print (e.g. "Address: ").</param>
   /// <param name="value">The numeric value to print right after the label.</param>
   ///
   void println(const char* label, uint32_t value)
   {
      println(label, std::to_string(value).c_str());
   }

   ///
   /// <summary>
   /// Connects to WiFi via WiFiX (WiFiMulti-based), printing a "WiFi..." label and "OK"/"FAILED"
   /// based on the result, to Serial and, on display-capable boards, the display as well.
   /// Optionally drives an IStatus indicator through the WIFI_CONNECTING phase. Once connected,
   /// the status indicator (if provided) is advanced to SERVICES_CONNECTING to reflect the next
   /// initialization phase, and the system clock is synced via NTP (auto-detecting the local
   /// timezone), printing a "Time..." label with the resulting synchronized time; needed for
   /// calendar-based features like Rebooter's midnight reboot to fire at the correct wall-clock time.
   /// </summary>
   /// <param name="ssid">The WiFi network name.</param>
   /// <param name="password">The WiFi network password.</param>
   /// <param name="status">Optional status indicator updated to WIFI_CONNECTING while connecting, then SERVICES_CONNECTING once connected.</param>
   /// <param name="syncTime">True to sync the system clock via NTP after connecting.</param>
   /// <returns>True if the WiFi connection succeeded; otherwise false.</returns>
   ///
   bool initWifi(const char* ssid, const char* password, IStatus* status = nullptr, bool syncTime = true)
   {
      if (status != nullptr)
      {
         status->setStatus(Status::WIFI_CONNECTING);
      }

      printInitLabel("WiFi... ");
      Logger.logPartial("WiFi... ");

      _retryTimeSync = syncTime;
      if (_wifiX == nullptr)
      {
         _wifiX = new WiFiX(ssid, password);
      }

      if (!_wifiX->connect())
      {
         printInitValue("FAILED", Color::RED);
         Logger.log("FAILED");

         std::string message = std::string("WiFi connect failed: ") + WiFiX::statusString();
         printInitLabel(message.c_str(), Color::RED);
         printInitValue("");
         return false;
      }

      printInitValue(WiFi.localIP().toString().c_str());
      Logger.log(WiFi.localIP().toString());

      if (status != nullptr)
      {
         status->setStatus(Status::SERVICES_CONNECTING);
      }

      if (syncTime)
      {
         printInitLabel("Time... ");
         Logger.logPartial("Time... ");
         TimeSync::syncWithAutoTimezone("pool.ntp.org", "time.nist.gov");

         Color timeColor = TimeSync::isSynced() ? Color::VALUE : Color::RED;
         printInitValue(TimeSync::localTimeString().c_str(), timeColor);
         Logger.log(TimeSync::localTimeString());
      }

      return true;
   }

   ///
   /// <summary>
   /// Connects to WiFi via WiFiX without touching the display or any status indicator,
   /// logging progress only through Logger (which echoes to Serial). Used by Safe Mode so
   /// the device can connect to WiFi even when the display or board peripherals haven't
   /// been initialized.
   /// </summary>
   /// <param name="ssid">The WiFi network name.</param>
   /// <param name="password">The WiFi network password.</param>
   /// <param name="syncTime">True to sync the system clock via NTP after connecting.</param>
   /// <returns>True if the WiFi connection succeeded; otherwise false.</returns>
   ///
   bool initWifiHeadless(const char* ssid, const char* password, bool syncTime = false)
   {
      Util::setSetupStep("WiFi... ");
      Logger.logPartial("WiFi... ");

      if (_wifiX == nullptr)
      {
         _wifiX = new WiFiX(ssid, password);
      }

      if (!_wifiX->connect())
      {
         Logger.log("FAILED");
         Logger.log(std::string("WiFi connect failed: ") + WiFiX::statusString(), LogSeverity::ERROR);
         return false;
      }

      Util::feedSetupWatchdog();
      Logger.log(WiFi.localIP().toString());

      _retryTimeSync = syncTime;

      if (syncTime)
      {
         Util::setSetupStep("Time... ");
         Logger.logPartial("Time... ");
         TimeSync::syncWithAutoTimezone("pool.ntp.org", "time.nist.gov");
         Util::feedSetupWatchdog();
         Logger.log(TimeSync::localTimeString());
      }

      return true;
   }

   ///
   /// <summary>
   /// Ensures WiFi is connected, reconnecting if needed, using the WiFiX instance created by
   /// initWifi(). Intended for periodic use from loop() to detect and recover from dropped
   /// connections. Optionally drives an IStatus indicator through the WIFI_CONNECTING/RUNNING
   /// phases while reconnecting.
   /// </summary>
   /// <param name="status">Optional status indicator updated while reconnecting.</param>
   /// <returns>True when connected; otherwise false</returns>
   ///
   bool ensureWiFiConnected(IStatus* status = nullptr)
   {
      ASSERT(_wifiX != nullptr);

      if (_retryTimeSync && !TimeSync::isSynced() && _wifiX->isConnected() && _timeSyncRetryTimer.ready())
      {
         TimeSync::startSyncWithAutoTimezone("pool.ntp.org", "time.nist.gov");
         Logger.log("Retrying time sync", LogSeverity::INFO, "Time");
      }

      // Only drive
      // actually needed. Calling setStatus() unconditionally every loop() iteration - even
      // when WiFi is already connected - hammers the NeoPixel driver (show() disables
      // interrupts while bit-banging) back-to-back with no throttling, which can starve other
      // tasks long enough to trip the interrupt/task watchdog and cause a panic reset.
      if (_wifiX->isConnected())
      {
         return true;
      }

      if (status != nullptr)
      {
         status->setStatus(Status::WIFI_CONNECTING);
      }

      bool isConnected = _wifiX->ensureConnected();

      if (status != nullptr && isConnected)
      {
         status->setStatus(Status::RUNNING);
      }

      return isConnected;
   }

   ///
   /// <summary>
   /// Initializes a single sensor, printing a label and a success message (default "OK")
   /// or "NOT FOUND" on display-capable boards, and logging the same combined text to the
   /// LogServer (which also echoes it to Serial); see Logger.logPartial()/log().
   /// </summary>
   /// <param name="label">The sensor label to print and log (e.g. "Sensor 0 (New Surface)").</param>
   /// <param name="initFunc">Function that initializes the sensor and returns true on success.</param>
   /// <param name="successLabelFunc">Optional function called only on success to produce the
   /// success message (e.g. the detected sensor type) in place of "OK".</param>
   /// <returns>True if the sensor was found/initialized successfully.</returns>
   ///
   bool initSensor(const char* label, bool (*initFunc)(), const char* (*successLabelFunc)() = nullptr)
   {
      printInitLabel((std::string(label) + "... ").c_str());
      Logger.logPartial(std::string(label) + "... ");

      bool success = initFunc();
      if (success)
      {
         const char* successLabel = successLabelFunc != nullptr ? successLabelFunc() : "OK";
         printInitValue(successLabel);
         Logger.log(successLabel);
      }
      else
      {
         printInitValue("NOT FOUND", Color::RED);
         Logger.log("NOT FOUND");
      }
      return success;
   }

   ///
   /// <summary>
   /// Begins connecting to a client/service (e.g. a WebSocket or InfluxDB client), printing a
   /// label to Serial and, on display-capable boards, the display as well. The actual
   /// success/failure text is left to the sketch's existing async callback (e.g.
   /// onStarted/onConnected) since that completion is library-specific and asynchronous.
   /// Optionally drives an IStatus indicator through the SERVICES_CONNECTING phase.
   /// </summary>
   /// <param name="label">The client/service label to print (e.g. "WebSocket").</param>
   /// <param name="beginFunc">Function that starts the client/service connection. May be a
   /// capturing lambda or std::function (e.g. one bound to a member object).</param>
   /// <param name="status">Optional status indicator updated to SERVICES_CONNECTING while connecting.</param>
   ///
   void initClient(const char* label, std::function<void()> beginFunc, IStatus* status = nullptr)
   {
      if (status != nullptr)
      {
         status->setStatus(Status::SERVICES_CONNECTING);
      }

      printInitLabel((std::string(label) + "... ").c_str());
      Logger.logPartial(std::string(label) + "... ");
      beginFunc();
   }

   ///
   /// <summary>
   /// Blocks until an async client/service connection either resolves (isDoneFunc()
   /// returns true) or CLIENT_CONNECT_TIMEOUT_MS elapses, calling loopFunc() and
   /// yielding via delay(1) on each iteration so the WebSocket/OTA task watchdog is
   /// never starved. Used to sequence multiple async connections (e.g. Telemetry then
   /// Logger) started via initClient()/DeviceServerClient::begin() so their "label... " completion
   /// text can never interleave, without changing either client's own async nature.
   /// </summary>
   /// <param name="isDoneFunc">Returns true once the connection has succeeded or failed (its own callback prints the result).</param>
   /// <param name="loopFunc">Services the connection; called once per iteration (e.g. client->loop()).</param>
   /// <returns>True if isDoneFunc() returned true before the timeout; false if the timeout expired first.</returns>
   ///
   bool waitForClient(std::function<bool()> isDoneFunc, std::function<void()> loopFunc)
   {
      unsigned long startTime = millis();

      while (!isDoneFunc())
      {
         if (millis() - startTime >= CLIENT_CONNECT_TIMEOUT_MS)
         {
            return false;
         }

         Util::feedSetupWatchdog();
         loopFunc();
         delay(1);
      }

      Util::feedSetupWatchdog();
      return true;
   }

   ///
   /// <summary>
   /// Records the current day as the reboot baseline and starts the scheduled daily
   /// reboot (via Rebooter), which self-drives via an internal timer. Call from
   /// setup(), after WiFi/time sync (e.g. after initWifi() or an InfluxDB begin() that
   /// syncs NTP).
   /// </summary>
   ///
   void enableRebooter()
   {
      _rebooter.begin();
   }

   ///
   /// <summary>
   /// Enables periodic (or on-demand) OTA firmware update checks and immediately performs
   /// one check (installing an update if available). The firmware and version-check URLs
   /// are both derived from sketchName per convention: this sketch publishes to a GitHub
   /// release tagged with its own name. WiFi must already be connected before calling this.
   /// On display-capable boards, use ArduinoWithDisplay::enableOTA() instead to also show
   /// download progress on the display.
   /// </summary>
   /// <param name="version">This sketch's own version string (e.g. "v1.0").</param>
   /// <param name="sketchName">This sketch's name (e.g. "Wind_Publisher"), used to derive its release URLs.</param>
   /// <param name="status">Optional status indicator set to FAILED if no OTA download partition is found.</param>
   /// <param name="onUpdateAvailable">Optional handler, notified with the newly detected version string just before it's installed.</param>
   /// <param name="restartBeforeUpdate">If true, stage requested updates in RTC memory and reboot into a clean OTA-only boot before downloading.</param>
   ///
   void enableOTA(
      const char* version,
      const char* sketchName,
      IStatus* status = nullptr,
      OTAUpdateEventHandler* onUpdateAvailable = nullptr,
      bool restartBeforeUpdate = false)
   {
      _ota = new OTAUpdater(version);
      _otaLoggingHandler.next = onUpdateAvailable;
      _ota->setHandler(&_otaLoggingHandler);
      _ota->setStatus(status);
      _ota->setRestartBeforeUpdate(restartBeforeUpdate);
   }
   ///
   /// <summary>
   /// Drives the (if enabled) periodic OTA update check. Call once per loop() iteration.
   /// </summary>
   ///
   void checkForOTA()
   {
      if (_ota != nullptr)
      {
         _ota->loop();
      }
   }
};
