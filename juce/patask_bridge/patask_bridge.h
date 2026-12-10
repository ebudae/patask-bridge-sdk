/*
  ==============================================================================

  BEGIN_JUCE_MODULE_DECLARATION

   ID:                 patask_bridge
   vendor:             Keets and Sun
   version:            0.3.1
   name:               PaTask Live Bridge SDK
   description:        Native 1-click HTTPS bridge, self-declared capability registry, Suggest/Assisted/Autonomous safety controls, artifact uploader, drop-in toolbar, and optional audio telemetry/APVTS/MIDI helpers for connecting JUCE applications and plugins to PaTask.
   website:            https://patask.app
   license:            MIT
   minimumCppStandard: 17

   dependencies:       juce_core, juce_data_structures, juce_events, juce_graphics, juce_gui_basics, juce_audio_basics, juce_audio_processors

  END_JUCE_MODULE_DECLARATION

  ==============================================================================
*/

#pragma once
#define PATASK_BRIDGE_H_INCLUDED

// Set PATASK_BRIDGE_ENABLE_AUDIO=0 in desktop tools that do not need audio/DAW helpers.
#ifndef PATASK_BRIDGE_ENABLE_AUDIO
 #define PATASK_BRIDGE_ENABLE_AUDIO 1
#endif

// Set PATASK_BRIDGE_USE_MAC_KEYCHAIN=1 for Apple Developer ID signed macOS releases to store session tokens in macOS Keychain.
// Leave 0 for ad-hoc signed local dev builds to avoid Keychain password prompts on every rebuild.
// On Windows, user-scoped DPAPI (CryptProtectData) is enabled automatically with zero prompts.
#ifndef PATASK_BRIDGE_USE_MAC_KEYCHAIN
 #define PATASK_BRIDGE_USE_MAC_KEYCHAIN 0
#endif

#include <juce_core/juce_core.h>
#include <juce_data_structures/juce_data_structures.h>
#include <juce_events/juce_events.h>
#include <juce_graphics/juce_graphics.h>
#include <juce_gui_basics/juce_gui_basics.h>

// Core SDK
#include "core/PataskTypes.h"
#include "core/PataskBridgeClient.h"

// Optional Audio Domain Pack
#if PATASK_BRIDGE_ENABLE_AUDIO
 #include <juce_audio_basics/juce_audio_basics.h>
 #include <juce_audio_processors/juce_audio_processors.h>
 #include "audio/PataskAudioTypes.h"
 #include "audio/PataskSpectralMeter.h"
 #include "audio/PataskMidiInjector.h"
 #include "audio/PataskApvtsController.h"
#endif

// Drop-in UI toolbar (optional SpectralMeter adapter active when PATASK_BRIDGE_ENABLE_AUDIO=1)
#include "ui/PataskBridgeBar.h"
