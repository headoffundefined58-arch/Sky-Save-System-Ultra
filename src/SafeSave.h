#pragma once

// ----------------------------------------------------------------------------
// SafeSave - Phantom Blade Zero style save protection.
//
// Two rules, both enforced at the single engine entry point that every save
// goes through (BGSSaveLoadManager::Save -> Save_Impl):
//
//   1. NEVER OVERWRITE.  Before the engine writes a manual/quick save, the
//      hook replaces the base name with a new monotonically numbered slot in
//      the SSS-Ultra namespace.  The engine itself writes both the .ess and
//      its .skse co-save under that new name, so the co-save stays paired and
//      SkyUI MCM registrations survive.  No old file is copied over, renamed
//      or deleted by this plugin.
//
//      Auto saves are the deliberate exception: they rotate through three
//      SSS-Ultra-AutoN slots, exactly like the AUTO slots of Phantom Blade
//      Zero.  The player can never write into those names by hand.
//
//   2. SAVE ONLY WHEN SAFE ("virtual bell").  Phantom Blade Zero only lets you
//      save at a lit bell - a guaranteed calm spot.  Skyrim has no bell, so we
//      synthesise one from engine state: combat, nearby hostile, bleedout,
//      killmove, paired/scripted animation (including lab scenes), dialogue or
//      heavy menus, and the post-load cooldown all mark the moment unsafe.
//      On an unsafe save the engine write is skipped (the hook reports success
//      so no error dialog appears) and a HUD toast names the reason.
//
// The hook is installed at kDataLoaded through the SKSE trampoline.  A C++
// exception is never allowed to escape the hook thunk: doing that terminates
// the process.
// ----------------------------------------------------------------------------

#include <cstdint>
#include <string>
#include <vector>

namespace S3U::SafeSave
{
	struct Status
	{
		bool          installed{ false };
		bool          enabled{ false };
		std::uint64_t savesSeen{ 0 };
		std::uint64_t savesBlocked{ 0 };
		std::uint64_t slotsCreated{ 0 };
		std::uint64_t lastSlot{ 0 };
		std::string   lastReason;
		std::string   note;
	};

	const Status& Last();

	// Install the Save_Impl call hook.  Call once, on kDataLoaded.  Safe to
	// call again: installation is idempotent.
	void Initialize();

	// Mark the moment a save finished loading - starts the safe cooldown.
	void OnLoaded();

	// Human-readable list of the reasons the LAST save was blocked.
	std::vector<std::string> LastBlockReasons();
}
