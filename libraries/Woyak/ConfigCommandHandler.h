#pragma once

#include <Preferences.h>
#include <span>
#include <sstream>
#include <string>

#include "DeviceServerClient.h"

///
/// <summary>
/// Shared base for classes that resolve a site (chosen from a fixed list) and location
/// (free text) pair and expose them remotely via the "GetConfig"/"SetConfig"
/// DeviceServer commands, including the interactive shell "SetConfig" prompt flow (no
/// arguments, answered line-by-line like the Serial setup prompt). Subclasses
/// (SiteLocationResolver, MonitorSketch) own their own resolve/prompt-on-boot sequence
/// and persistence timing, but share the command registration, validation, persistence,
/// and interactive prompting logic here. Subclasses may add extra config keys (e.g.
/// MonitorSketch's "bucket") by overriding _extraConfigText() and _trySetExtraConfig().
/// Only one DeviceServerClient::onCommand()/onConfigCommand() handler is supported at a
/// time, so don't use a subclass of this class if the sketch registers its own handler.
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

   /// <summary>True if the sketch replaces the single "location" key with its own custom location keys (e.g. location1..location3).</summary>
   bool _skipBaseLocation = false;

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

         if (strcasecmp(_siteName.c_str(), value.c_str()) == 0)
         {
            return "site is unchanged (\"" + value + "\").";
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
   /// Handles the "GetConfig"/"SetConfig" commands registered via _enableConfigCommands().
   /// Registered with DeviceServerClient::onConfigCommand() since it only accepts a
   /// captureless function pointer.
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
   /// Registers the "GetConfig"/"SetConfig" commands with DeviceServerClient via
   /// onConfigCommand(), letting the DeviceServer list and remotely change this device's
   /// persisted config. Changes made via "SetConfig" are saved to Preferences but
   /// require a "Restart" command to take effect, since site/location are only resolved
   /// at boot. Listed alongside the built-ins (not under "Help -s"), since these commands
   /// are shared across sketches rather than custom to this one.
   /// </summary>
   /// <param name="commands">The subclass's CommandInfo array, listed by "Help" alongside the built-ins.</param>
   /// <param name="count">Number of entries in commands.</param>
   ///
   void _enableConfigCommands(const DeviceServerClient::CommandInfo* commands, size_t count)
   {
      _configInstance = this;
      DeviceServerClient::onConfigCommand(_onConfigCommand, commands, count);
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
};
