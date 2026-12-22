#pragma once

#include <Preferences.h>
#include <span>
#include <sstream>
#include <string>
#include <vector>

#include "DeviceServerClient.h"

///
/// <summary>
/// Shared base for classes that resolve a site (chosen from a fixed list) and location
/// (free text) pair and expose them remotely via the "GetConfig"/"SetConfig"/
/// "ExportConfig"/"ImportConfig" DeviceServer commands, including the interactive shell
/// "SetConfig" prompt flow (no arguments, answered line-by-line like the Serial setup
/// prompt). Subclasses (SiteLocationResolver, MonitorSketch) own their own resolve/
/// prompt-on-boot sequence and persistence timing, but share the command registration,
/// validation, persistence, and interactive prompting logic here. Subclasses may add
/// extra config keys (e.g. MonitorSketch's "bucket") by overriding _extraConfigText()
/// and _trySetExtraConfig(). Only one DeviceServerClient::onCommand()/onConfigCommand()
/// handler is supported at a time, so don't use a subclass of this class if the sketch
/// registers its own handler.
/// </summary>
///
class ConfigCommandHandler
{
protected:
   static constexpr auto SITE_KEY = "site";
   static constexpr auto LOCATION_KEY = "location";

   const char* _preferencesNamespace = nullptr;
   std::span<const char* const> _siteOptions;
   String _siteName;
   String _locationName;
   Preferences* _commandPreferences = nullptr;

   /// <summary>Site name chosen during an in-progress interactive SetConfig prompt (see _sendSitePrompt()), pending location entry.</summary>
   String _pendingSiteSelection;

   /// <summary>Accumulated "key=value" lines for values persisted during the in-progress interactive SetConfig prompt, printed together once the flow completes (see _finishInteractiveConfig()).</summary>
   std::string _pendingInteractiveSummary;

   /// <summary>True if a boot-only setting (site, location, or bucket) changed during the in-progress interactive SetConfig flow.</summary>
   bool _interactiveRestartRequired = false;

   /// <summary>The single instance, used by the static _onConfigCommand() bridge function (DeviceServerClient::onCommand() only accepts a captureless function pointer).</summary>
   inline static ConfigCommandHandler* _configInstance = nullptr;

   /// <summary>Optional sketch-supplied callback returning extra "key=value" lines for GetConfig.</summary>
   std::string (*_extraConfigTextCallback)() = nullptr;

   /// <summary>Optional sketch-supplied callback handling extra keys in SetConfig.</summary>
   bool (*_extraSetConfigCallback)(const std::string& key, const std::string& value, std::string& result) = nullptr;

   /// <summary>Optional sketch-supplied callback invoked during the interactive SetConfig shell flow after site/location are collected.</summary>
   void (*_extraInteractivePromptCallback)() = nullptr;

   /// <summary>Optional sketch-supplied callback populating extra portable key/value pairs for ExportConfig.</summary>
   void (*_extraExportConfigCallback)(JsonObject out) = nullptr;

   /// <summary>Optional sketch-supplied callback invoked before ImportConfig applies keys (e.g. to reset channel tables to defaults).</summary>
   void (*_beforeImportConfigCallback)(JsonObjectConst in) = nullptr;

   /// <summary>Optional sketch-supplied callback invoked after ImportConfig finishes applying keys (e.g. to sync telemetry topics and refresh the display once).</summary>
   void (*_afterImportConfigCallback)(JsonObjectConst in) = nullptr;

   /// <summary>True if the sketch replaces the single "location" key with its own custom location keys (e.g. location1..location3).</summary>
   bool _skipBaseLocation = false;

   /// <summary>ExportConfig/ImportConfig command metadata automatically appended in _enableConfigCommands().</summary>
   static constexpr DeviceServerClient::CommandInfo EXPORT_IMPORT_COMMANDS[] = {
      { "ExportConfig", "Exports the current configuration as JSON for backup or cloning", { "ec" }, {}, false, { "Config" } },
      {
         "ImportConfig",
         "Imports a JSON configuration produced by ExportConfig",
         { "ic" },
         {
            { "json", "JSON object of config key/value pairs", true },
         },
         false,
         { "Config" },
      },
   };

   /// <summary>Combined list of subclass config commands plus ExportConfig/ImportConfig, kept alive for DeviceServerClient::onConfigCommand().</summary>
   std::vector<DeviceServerClient::CommandInfo> _registeredConfigCommands;

   ///
   /// <summary>
   /// Returns additional "key=value" line(s) to append to the GetConfig response, or
   /// empty if the subclass has no extra config values. Overridden by subclasses that
   /// add config keys beyond site/location (e.g. MonitorSketch's bucket).
   /// </summary>
   /// <returns>Extra config text (no leading/trailing newline), or empty.</returns>
   ///
   virtual std::string _extraConfigText()
   {
      if (_extraConfigTextCallback != nullptr)
      {
         return _extraConfigTextCallback();
      }
      return std::string();
   }

   ///
   /// <summary>
   /// Populates subclass-specific portable config key/value pairs into the JSON object
   /// returned by ExportConfig. Uses _extraExportConfigCallback if registered; otherwise
   /// parses any plain "key=value" lines returned by _extraConfigText().
   /// </summary>
   /// <param name="out">Target JSON object to populate.</param>
   ///
   virtual void _exportExtraConfig(JsonObject out)
   {
      if (_extraExportConfigCallback != nullptr)
      {
         _extraExportConfigCallback(out);
         return;
      }

      std::string extra = _extraConfigText();
      if (extra.empty())
      {
         return;
      }

      std::istringstream lines(extra);
      std::string line;
      while (std::getline(lines, line))
      {
         size_t eq = line.find('=');
         if (eq == std::string::npos || eq == 0)
         {
            continue;
         }

         std::string key = line.substr(0, eq);
         if (key.find(' ') != std::string::npos || key.find('\t') != std::string::npos)
         {
            continue;
         }

         std::string val = line.substr(eq + 1);
         out[key] = val;
      }
   }

   ///
   /// <summary>
   /// Hook invoked by ImportConfig after the JSON payload has been validated as a
   /// non-empty object, before individual keys are applied via _setConfig().
   /// </summary>
   /// <param name="in">Parsed JSON object being imported.</param>
   ///
   virtual void _beforeImportConfig(JsonObjectConst in)
   {
      if (_beforeImportConfigCallback != nullptr)
      {
         _beforeImportConfigCallback(in);
      }
   }

   ///
   /// <summary>
   /// Hook invoked by ImportConfig after all keys in the JSON payload have been processed.
   /// </summary>
   /// <param name="in">Parsed JSON object that was imported.</param>
   ///
   virtual void _afterImportConfig(JsonObjectConst in)
   {
      if (_afterImportConfigCallback != nullptr)
      {
         _afterImportConfigCallback(in);
      }
   }

   ///
   /// <summary>
   /// Attempts to persist a config key beyond site/location (e.g. MonitorSketch's
   /// bucket). Overridden by subclasses that support extra config keys.
   /// </summary>
   /// <param name="key">The config key, already known not to be "site" or "location".</param>
   /// <param name="value">The new value.</param>
   /// <param name="result">Set to the response message when the key is recognized.</param>
   /// <returns>True if the key was recognized (whether or not the value was valid); otherwise false.</returns>
   ///
   virtual bool _trySetExtraConfig(const std::string& key, const std::string& value, std::string& result)
   {
      if (_extraSetConfigCallback != nullptr)
      {
         return _extraSetConfigCallback(key, value, result);
      }
      (void)key;
      (void)value;
      (void)result;
      return false;
   }

   ///
   /// <summary>
   /// Builds the "GetConfig" response text: the current site and location, plus any
   /// subclass-supplied extra config values (see _extraConfigText()).
   /// </summary>
   /// <returns>The formatted config text.</returns>
   ///
   std::string _getConfigText()
   {
      std::string text = std::string("site=") + _siteName.c_str();
      if (!_skipBaseLocation)
      {
         text += std::string("\nlocation=") + _locationName.c_str();
      }
      std::string extra = _extraConfigText();
      if (!extra.empty())
      {
         text += "\n" + extra;
      }
      return text;
   }

   ///
   /// <summary>
   /// Persists a new config value to Preferences via _commandPreferences, validating
   /// site against _siteOptions (location is free text; other keys are delegated to
   /// _trySetExtraConfig()). Does not take effect until the device is restarted, since
   /// site/location are only resolved at boot.
   /// </summary>
   /// <param name="key">Which value to change, e.g. "site" or "location".</param>
   /// <param name="value">The new value.</param>
   /// <param name="includeRestartNote">If true, appends a "Restart required to apply." note to the result.</param>
   /// <returns>A response message describing the result.</returns>
   ///
   std::string _setConfig(const std::string& key, const std::string& value, bool includeRestartNote = true)
   {
      if (strcasecmp(key.c_str(), "site") == 0)
      {
         if (value.empty())
         {
            return "Error: value must not be empty";
         }

         if (strcasecmp(_siteName.c_str(), value.c_str()) == 0)
         {
            return "site is unchanged (\"" + value + "\").";
         }

         if (_siteOptions.empty())
         {
            return "Error: this device doesn't support changing site";
         }

         bool valid = false;
         for (const char* option : _siteOptions)
         {
            if (strcasecmp(option, value.c_str()) == 0)
            {
               valid = true;
               break;
            }
         }
         if (!valid)
         {
            return "Error: unknown site \"" + value + "\"";
         }

         _persistString(SITE_KEY, value.c_str());
         return "Saved site=\"" + value + "\"." + (includeRestartNote ? " Restart required to apply." : "");
      }
      else if (strcasecmp(key.c_str(), "location") == 0)
      {
         if (value.empty())
         {
            return "Error: value must not be empty";
         }

         if (_skipBaseLocation)
         {
            return _hasExtraInteractivePrompt()
               ? "Error: use location1, location2, or location3 on this device"
               : "Error: this device doesn't support setting location";
         }

         if (strcmp(_locationName.c_str(), value.c_str()) == 0)
         {
            return "location is unchanged (\"" + value + "\").";
         }

         _persistString(LOCATION_KEY, value.c_str());
         return "Saved location=\"" + value + "\"." + (includeRestartNote ? " Restart required to apply." : "");
      }

      std::string result;
      if (_trySetExtraConfig(key, value, result))
      {
         return result;
      }

      if (value.empty())
      {
         return "Error: value must not be empty";
      }

      return "Error: unknown config key \"" + key + "\"";
   }

   ///
   /// <summary>
   /// Persists a single string value to Preferences under _preferencesNamespace.
   /// </summary>
   /// <param name="key">Preferences key.</param>
   /// <param name="value">Value to store.</param>
   ///
   void _persistString(const char* key, const char* value)
   {
      _commandPreferences->begin(_preferencesNamespace, false);
      _commandPreferences->putString(key, value);
      _commandPreferences->end();
   }

   ///
   /// <summary>
   /// Serializes the device's portable configuration (site, location unless skipped, and
   /// any subclass/sketch extra config) to a compact single-line JSON object string.
   /// </summary>
   /// <returns>Compact JSON string representing the current configuration.</returns>
   ///
   std::string _exportConfigJson()
   {
      JsonDocument doc;
      JsonObject root = doc.to<JsonObject>();

      if (!_siteName.isEmpty())
      {
         root[SITE_KEY] = _siteName.c_str();
      }
      if (!_skipBaseLocation && !_locationName.isEmpty())
      {
         root[LOCATION_KEY] = _locationName.c_str();
      }

      _exportExtraConfig(root);

      std::string out;
      serializeJson(doc, out);
      return out;
   }

   ///
   /// <summary>
   /// Parses a JSON object produced by ExportConfig and applies each key/value pair via
   /// _setConfig(), invoking _beforeImportConfig() before and _afterImportConfig() after.
   /// </summary>
   /// <param name="jsonText">Raw JSON object text passed to ImportConfig.</param>
   /// <returns>Human-readable summary of applied, unchanged, and failed keys.</returns>
   ///
   std::string _importConfigJson(const std::string& jsonText)
   {
      if (jsonText.empty())
      {
         return "Error: usage ImportConfig <json>";
      }

      JsonDocument doc;
      DeserializationError err = deserializeJson(doc, jsonText);
      if (err)
      {
         return std::string("Error: invalid JSON (") + err.c_str() + ")";
      }

      if (!doc.is<JsonObject>())
      {
         return "Error: expected a JSON object";
      }

      JsonObject root = doc.as<JsonObject>();
      if (root.size() == 0)
      {
         return "Error: JSON object is empty";
      }

      JsonObjectConst constRoot = root;
      _beforeImportConfig(constRoot);

      size_t appliedCount = 0;
      size_t unchangedCount = 0;
      size_t errorCount = 0;
      bool restartRequired = false;
      std::string errorLines;

      for (JsonPair kv : root)
      {
         std::string key = kv.key().c_str();
         std::string value;
         if (kv.value().is<const char*>())
         {
            value = kv.value().as<const char*>();
         }
         else if (kv.value().is<bool>())
         {
            value = kv.value().as<bool>() ? "on" : "off";
         }
         else if (!kv.value().isNull())
         {
            serializeJson(kv.value(), value);
         }

         std::string res = _setConfig(key, value, true);
         if (res.rfind("Error:", 0) == 0)
         {
            errorCount++;
            errorLines += "\n  " + key + ": " + res;
         }
         else if (res.find("is unchanged") != std::string::npos)
         {
            unchangedCount++;
         }
         else
         {
            appliedCount++;
            if (res.find("Restart required") != std::string::npos)
            {
               restartRequired = true;
            }
         }
      }

      _afterImportConfig(constRoot);

      std::ostringstream summary;
      if (appliedCount == 0 && errorCount == 0)
      {
         summary << "No changes (" << unchangedCount << " value(s) unchanged).";
      }
      else
      {
         summary << "Imported " << appliedCount << " config value(s)";
         if (unchangedCount > 0)
         {
            summary << " (" << unchangedCount << " unchanged)";
         }
         summary << ".";
         if (restartRequired)
         {
            summary << " Restart required to apply.";
         }
      }

      if (errorCount > 0)
      {
         summary << "\nErrors (" << errorCount << "):" << errorLines;
      }

      return summary.str();
   }

   ///
   /// <summary>
   /// Handles the "GetConfig"/"SetConfig"/"ExportConfig"/"ImportConfig" commands
   /// registered via _enableConfigCommands(). Registered with
   /// DeviceServerClient::onConfigCommand() since it only accepts a captureless function pointer.
   /// </summary>
   /// <param name="command">Full command text received from the DeviceServer.</param>
   /// <returns>True if the command was recognized and handled; otherwise false.</returns>
   ///
   static bool _onConfigCommand(const char* command)
   {
      std::istringstream stream(command);
      std::string verb;
      stream >> verb;

      if (strcasecmp(verb.c_str(), "GetConfig") == 0)
      {
         DeviceServerClient::respond(_configInstance->_getConfigText().c_str());
         return true;
      }
      if (strcasecmp(verb.c_str(), "ExportConfig") == 0)
      {
         DeviceServerClient::respond(_configInstance->_exportConfigJson().c_str());
         return true;
      }
      if (strcasecmp(verb.c_str(), "ImportConfig") == 0)
      {
         std::string jsonText;
         std::getline(stream >> std::ws, jsonText);
         DeviceServerClient::respond(_configInstance->_importConfigJson(jsonText).c_str());
         return true;
      }
      if (strcasecmp(verb.c_str(), "SetConfig") == 0)
      {
         std::string key;
         stream >> key;

         if (key.empty())
         {
            if (DeviceServerClient::isShellCommand())
            {
               _configInstance->_pendingInteractiveSummary.clear();
               _configInstance->_pendingSiteSelection = "";
               _configInstance->_interactiveRestartRequired = false;
               _configInstance->_sendSitePrompt();
            }
            else
            {
               DeviceServerClient::respond("Error: usage SetConfig <key> <value> (issue SetConfig with no arguments from the shell to be prompted instead)");
            }
            return true;
         }

         std::string value;
         std::getline(stream >> std::ws, value);
         std::string response = _configInstance->_setConfig(key, value);
         if (!response.empty())
         {
            DeviceServerClient::respond(response.c_str());
         }
         return true;
      }
      return false;
   }

   ///
   /// <summary>
   /// Persists a config value via _setConfig() during the interactive SetConfig flow,
   /// accumulating a plain "key=value" line into _pendingInteractiveSummary on success
   /// (all such lines are printed together once the flow completes; see
   /// _finishInteractiveConfig()), or printing an "Error: ..." line immediately on
   /// failure.
   /// </summary>
   /// <param name="key">Which value to change, e.g. "site", "location", or "bucket".</param>
   /// <param name="value">The new value.</param>
   ///
   void _applyInteractiveConfig(const std::string& key, const std::string& value)
   {
      std::string result = _setConfig(key, value, true);
      if (result.rfind("Error:", 0) == 0)
      {
         DeviceServerClient::shell().println(result.c_str());
         return;
      }

      if (result.find("Restart required") != std::string::npos)
      {
         _interactiveRestartRequired = true;
      }

      if (!_pendingInteractiveSummary.empty())
      {
         _pendingInteractiveSummary += "\n";
      }
      _pendingInteractiveSummary += key + "=" + value;
   }

   ///
   /// <summary>
   /// Completes the interactive SetConfig flow: prints the accumulated "key=value"
   /// summary (see _applyInteractiveConfig()) and responds with whether a restart is
   /// required to apply changed boot-only settings.
   /// </summary>
   ///
   void _finishInteractiveConfig()
   {
      if (!_pendingInteractiveSummary.empty())
      {
         DeviceServerClient::shell().println(_pendingInteractiveSummary.c_str());
         _pendingInteractiveSummary.clear();
      }

      bool restartRequired = _interactiveRestartRequired;
      _interactiveRestartRequired = false;
      DeviceServerClient::respond(restartRequired ? "Restart required to apply." : "Done.");
   }

   ///
   /// <summary>
   /// Writes the "Select a site" prompt to the shell channel and registers
   /// _onInteractiveSiteAnswer() to handle the next shell input line as the answer. Used
   /// by the no-argument "SetConfig" shell command to mirror the Serial setup prompt.
   /// </summary>
   ///
   void _sendSitePrompt()
   {
      if (_siteOptions.empty())
      {
         _pendingSiteSelection = "";
         _sendLocationPrompt();
         return;
      }

      if (_siteOptions.size() == 1)
      {
         _pendingSiteSelection = _siteOptions[0];
         _sendLocationPrompt();
         return;
      }

      DeviceServerClient::shell().println("Select a site:");
      for (size_t i = 0; i < _siteOptions.size(); i++)
      {
         DeviceServerClient::shell().print("  ");
         DeviceServerClient::shell().print(i + 1);
         DeviceServerClient::shell().print(": ");
         DeviceServerClient::shell().println(_siteOptions[i]);
      }

      String label = "Enter selection (1-" + String(_siteOptions.size()) + ")";
      if (_siteName.length() > 0)
      {
         label += " [" + _siteName + "]";
      }
      label += ": ";
      DeviceServerClient::shell().print(label);
      DeviceServerClient::shell().flushOutput();

      DeviceServerClient::promptShellLine(_onInteractiveSiteAnswer);
   }

   ///
   /// <summary>
   /// Handles the answer to the interactive SetConfig site prompt sent via
   /// promptShellLine(): a blank answer keeps the current site (if any), otherwise
   /// validates the selection, reprompting if invalid; once a site is settled on,
   /// prompts for the location.
   /// </summary>
   /// <param name="line">The shell input line entered in response to the site prompt.</param>
   ///
   static void _onInteractiveSiteAnswer(const char* line)
   {
      String input = String(line);
      input.trim();

      if (input.length() == 0 && _configInstance->_siteName.length() > 0)
      {
         _configInstance->_pendingSiteSelection = _configInstance->_siteName;
         _configInstance->_sendLocationPrompt();
         return;
      }

      long selection = input.toInt();

      if (selection < 1 || selection > (long)_configInstance->_siteOptions.size())
      {
         DeviceServerClient::shell().println("Invalid selection.");
         _configInstance->_sendSitePrompt();
         return;
      }

      _configInstance->_pendingSiteSelection = _configInstance->_siteOptions[selection - 1];
      _configInstance->_sendLocationPrompt();
   }

   ///
   /// <summary>
   /// Writes the "Enter location" prompt to the shell channel (unless skipped via
   /// _skipBaseLocation), showing the current location (if any) as the default, and
   /// registers _onInteractiveLocationAnswer() to handle the next shell input line as the answer.
   /// </summary>
   ///
   void _sendLocationPrompt()
   {
      if (_skipBaseLocation)
      {
         if (!_pendingSiteSelection.isEmpty())
         {
            _applyInteractiveConfig("site", _pendingSiteSelection.c_str());
         }
         if (_hasExtraInteractivePrompt())
         {
            _sendExtraPrompt();
         }
         else
         {
            _finishInteractiveConfig();
         }
         return;
      }

      String label = "Enter location";
      if (_locationName.length() > 0)
      {
         label += " [" + _locationName + "]";
      }
      label += ": ";
      DeviceServerClient::shell().print(label);
      DeviceServerClient::shell().flushOutput();
      DeviceServerClient::promptShellLine(_onInteractiveLocationAnswer);
   }

   ///
   /// <summary>
   /// Handles the answer to the interactive SetConfig location prompt sent via
   /// promptShellLine(): reprompts if empty, otherwise persists the selected site and
   /// entered location and responds with the result.
   /// </summary>
   /// <param name="line">The shell input line entered in response to the location prompt.</param>
   ///
   static void _onInteractiveLocationAnswer(const char* line)
   {
      String location = String(line);
      location.trim();

      if (location.length() == 0)
      {
         if (_configInstance->_locationName.length() > 0)
         {
            location = _configInstance->_locationName;
         }
         else
         {
            _configInstance->_sendLocationPrompt();
            return;
         }
      }

      if (!_configInstance->_pendingSiteSelection.isEmpty())
      {
         _configInstance->_applyInteractiveConfig("site", _configInstance->_pendingSiteSelection.c_str());
      }
      _configInstance->_applyInteractiveConfig("location", location.c_str());

      if (_configInstance->_hasExtraInteractivePrompt())
      {
         _configInstance->_sendExtraPrompt();
      }
      else
      {
         _configInstance->_finishInteractiveConfig();
      }
   }

   ///
   /// <summary>
   /// Returns true if a subclass or sketch callback has an extra interactive prompt (e.g.
   /// MonitorSketch's bucket or a sketch's multi-channel configuration) to show after the
   /// location step completes, during the interactive shell "SetConfig" flow.
   /// </summary>
   /// <returns>True if _sendExtraPrompt() should be called next; otherwise false.</returns>
   ///
   virtual bool _hasExtraInteractivePrompt()
   {
      return _extraInteractivePromptCallback != nullptr;
   }

   ///
   /// <summary>
   /// Sends the subclass's or sketch's extra interactive prompt and registers the callback
   /// for its answer. Only called when _hasExtraInteractivePrompt() returns true. The
   /// override or callback is responsible for calling finishInteractiveConfig() once done.
   /// </summary>
   ///
   virtual void _sendExtraPrompt()
   {
      if (_extraInteractivePromptCallback != nullptr)
      {
         _extraInteractivePromptCallback();
      }
   }

   ///
   /// <summary>
   /// Registers the "GetConfig"/"SetConfig"/"ExportConfig"/"ImportConfig" commands with
   /// DeviceServerClient via onConfigCommand(), letting the DeviceServer list, remotely
   /// change, export, and import this device's persisted config. Changes to boot-only
   /// keys are saved to Preferences and require a "Restart" command to take effect.
   /// Listed alongside the built-ins (not under "Help -s"), since these commands are
   /// shared across sketches rather than custom to this one.
   /// </summary>
   /// <param name="commands">The subclass's CommandInfo array, listed by "Help" alongside the built-ins.</param>
   /// <param name="count">Number of entries in commands.</param>
   ///
   void _enableConfigCommands(const DeviceServerClient::CommandInfo* commands, size_t count)
   {
      _configInstance = this;
      _registeredConfigCommands.clear();
      _registeredConfigCommands.reserve(count + std::size(EXPORT_IMPORT_COMMANDS));
      for (size_t i = 0; i < count; i++)
      {
         _registeredConfigCommands.push_back(commands[i]);
      }
      for (const DeviceServerClient::CommandInfo& cmd : EXPORT_IMPORT_COMMANDS)
      {
         _registeredConfigCommands.push_back(cmd);
      }
      DeviceServerClient::onConfigCommand(_onConfigCommand, _registeredConfigCommands.data(), _registeredConfigCommands.size());
   }

public:
   virtual ~ConfigCommandHandler() = default;

   ///
   /// <summary>Returns the resolved site name (empty until the subclass resolves it).</summary>
   ///
   const String& site() const
   {
      return _siteName;
   }

   ///
   /// <summary>Returns the resolved location name (empty until the subclass resolves it).</summary>
   ///
   const String& location() const
   {
      return _locationName;
   }

   ///
   /// <summary>
   /// Updates the resolved location name in memory, persists it to Preferences, and
   /// notifies DeviceServerClient immediately.
   /// </summary>
   /// <param name="location">Non-empty new location string.</param>
   ///
   virtual void setLocation(const char* location)
   {
      if (location == nullptr || location[0] == '\0' || _commandPreferences == nullptr || _preferencesNamespace == nullptr)
      {
         return;
      }

      _locationName = location;
      _persistString(LOCATION_KEY, location);
      DeviceServerClient::setLocation(location);
   }

   ///
   /// <summary>
   /// Appends a "key=value" line to the in-progress interactive SetConfig summary without
   /// re-invoking _setConfig() (useful when a custom interactive prompt flow persists its
   /// own values directly).
   /// </summary>
   /// <param name="key">Config key name.</param>
   /// <param name="value">Config value string.</param>
   ///
   void addInteractiveSummaryLine(const std::string& key, const std::string& value)
   {
      if (!_pendingInteractiveSummary.empty())
      {
         _pendingInteractiveSummary += "\n";
      }
      _pendingInteractiveSummary += key + "=" + value;
   }

   ///
   /// <summary>
   /// Completes the interactive SetConfig flow: prints the accumulated "key=value"
   /// summary and responds with whether a restart is required to apply changes.
   /// </summary>
   ///
   void finishInteractiveConfig()
   {
      _finishInteractiveConfig();
   }

   ///
   /// <summary>
   /// Registers sketch-specific callbacks to extend "GetConfig" and "SetConfig"
   /// with additional configuration keys and optional interactive shell prompts.
   /// </summary>
   /// <param name="getExtraText">Returns extra "key=value" lines for GetConfig.</param>
   /// <param name="setExtraKey">Validates and persists an extra key for SetConfig, returning true if the key was recognized.</param>
   /// <param name="interactivePrompt">Optional callback invoked during no-arg shell SetConfig after site/location are entered.</param>
   /// <param name="skipBaseLocation">If true, skips the single "location" prompt/key in favor of the sketch's custom location keys.</param>
   ///
   void onExtraConfig(
      std::string (*getExtraText)(),
      bool (*setExtraKey)(const std::string& key, const std::string& value, std::string& result),
      void (*interactivePrompt)() = nullptr,
      bool skipBaseLocation = false)
   {
      _extraConfigTextCallback = getExtraText;
      _extraSetConfigCallback = setExtraKey;
      _extraInteractivePromptCallback = interactivePrompt;
      _skipBaseLocation = skipBaseLocation;
   }

   ///
   /// <summary>
   /// Registers sketch-specific callbacks to customize "ExportConfig" and "ImportConfig"
   /// (e.g. when GetConfig prints a formatted table instead of plain "key=value" lines,
   /// or when ImportConfig needs to reset a channel table before applying imported keys).
   /// </summary>
   /// <param name="exportExtra">Populates extra portable key/value pairs into the exported JSON object.</param>
   /// <param name="beforeImport">Optional callback invoked after JSON validation and before keys are applied.</param>
   /// <param name="afterImport">Optional callback invoked after all imported keys have been processed.</param>
   ///
   void onConfigTransfer(
      void (*exportExtra)(JsonObject out),
      void (*beforeImport)(JsonObjectConst in) = nullptr,
      void (*afterImport)(JsonObjectConst in) = nullptr)
   {
      _extraExportConfigCallback = exportExtra;
      _beforeImportConfigCallback = beforeImport;
      _afterImportConfigCallback = afterImport;
   }
};
