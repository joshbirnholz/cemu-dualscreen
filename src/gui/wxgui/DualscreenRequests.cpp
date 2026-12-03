#include "wxgui/DualscreenRequests.h"

#include "wxgui/wxgui.h"
#include "wxgui/GraphicPacksWindow2.h"
#include "wxgui/MainWindow.h"
#include "wxgui/wxCemuConfig.h"
#include "Cafe/GraphicPack/GraphicPack2.h"
#include "Cafe/CafeSystem.h"
#include "Cafe/OS/libs/nfc/nfc.h"
#include "Cafe/OS/libs/nn_nfp/nn_nfp.h"
#include "Cafe/GameProfile/GameProfile.h"
#include "config/CemuConfig.h"
#include "audio/IAudioAPI.h"

#include "DualscreenSession.h"
#include "input/InputManager.h"
#include "input/ControllerFactory.h"
#include "input/emulated/WiimoteController.h"
#include "input/api/DualScreen/DualScreenController.h"
#if defined(SUPPORTS_WIIMOTE)
#include "input/api/Wiimote/WiimoteControllerProvider.h"
#include "input/api/Wiimote/NativeWiimoteController.h"
#endif

#include <wx/timer.h>

namespace
{
	// The running game's packs, as Cemu's window shows them with that game
	// selected: universal ones too, and only the presets their conditions
	// leave showing.
	std::vector<ds::ExternalGraphicPack> ListForRunningGame()
	{
		std::vector<ds::ExternalGraphicPack> packs;
		if (!CafeSystem::IsTitleRunning())
			return packs;
		const uint64 titleId = CafeSystem::GetForegroundTitleId();
		for (const auto& gp : GraphicPack2::GetGraphicPacks())
		{
			if (!gp->ContainsTitleId(titleId))
				continue;
			ds::ExternalGraphicPack pack;
			pack.id = gp->GetNormalizedPathString();
			pack.path = gp->GetVirtualPath();
			pack.name = gp->GetName();
			pack.description = gp->GetDescription();
			pack.enabled = gp->IsEnabled();
			pack.restart_needed = gp->RequiresRestart(true, true);
			std::vector<std::string> order;
			auto categorized = gp->GetCategorizedPresets(order);
			for (const auto& category : order)
			{
				ds::ExternalGraphicPack::Choice choice;
				choice.category = category;
				for (const auto& preset : categorized[category])
				{
					if (!preset->visible)
						continue;
					if (preset->active)
						choice.active = (int)choice.presets.size();
					choice.presets.push_back(preset->name);
				}
				if (!choice.presets.empty())
					pack.choices.push_back(std::move(choice));
			}
			packs.push_back(std::move(pack));
		}
		return packs;
	}

	// What OnTreeChoiceChanged() and OnActivePresetChanged() do in Cemu's
	// window, but for the pack Dualscreen named. False when there is no such
	// pack, or nothing changed.
	bool Apply(const ds::ExternalGraphicPackChange& change)
	{
		GraphicPackPtr pack;
		for (const auto& gp : GraphicPack2::GetGraphicPacks())
		{
			if (gp->GetNormalizedPathString() == change.id)
			{
				pack = gp;
				break;
			}
		}
		if (!pack)
		{
			cemuLog_log(LogType::Force, "Dualscreen: no graphics pack {} to change", change.id);
			return false;
		}
		const bool running = CafeSystem::IsTitleRunning() &&
							 pack->ContainsTitleId(CafeSystem::GetForegroundTitleId());
		if (change.kind == ds::ExternalGraphicPackChange::Kind::Enabled)
		{
			if (pack->IsEnabled() == change.enabled)
				return false;
			pack->SetEnabled(change.enabled);
			const bool restart = pack->RequiresRestart(true, false);
			if (running)
			{
				if (change.enabled)
				{
					GraphicPack2::ActivateGraphicPack(pack);
					if (!restart)
						GraphicPacksWindow2::ReloadPack(pack);
				}
				else
				{
					if (!restart)
						GraphicPacksWindow2::DeleteShadersFromRuntimeCache(pack);
					GraphicPack2::DeactivateGraphicPack(pack);
				}
			}
			cemuLog_log(LogType::Force, "Dualscreen: graphics pack {} turned {}{}", pack->GetName(),
						change.enabled ? "on" : "off",
						running && restart ? ", for when the game starts again" : "");
			return true;
		}
		pack->SetActivePreset(change.category, change.preset);
		// Only a pack in use has anything to load again; Reload() would
		// otherwise put one in use that is turned off.
		const bool restart = pack->RequiresRestart(false, true);
		if (running && pack->IsActivated() && !restart)
			GraphicPacksWindow2::ReloadPack(pack);
		cemuLog_log(LogType::Force, "Dualscreen: graphics pack {}: {}{}{}", pack->GetName(),
					change.category.empty() ? "" : change.category + " ", change.preset,
					running && restart ? ", for when the game starts again" : "");
		return true;
	}

	// Cemu's own settings that a Wii U game's Options in Dualscreen's quick
	// menu show: each with the words Dualscreen's menus use, the values it
	// takes, and how to read and set it.
	//
	// The first few Cemu keeps for every game alike; Dualscreen keeps each
	// game's choice and sets it as the game starts, falling back on
	// `defaultChoice`, so they behave per game too. They take effect at once,
	// as from Cemu's General settings window, which only ever sets the value.
	// CPU mode is Cemu's own per game, in the game's profile, and is read
	// when the game starts.
	struct Option
	{
		const char* id;
		const char* label;
		std::vector<std::string> choices;
		int (*get)();
		void (*set)(int);
		int defaultChoice = -1;
		bool restartNeeded = false;
		// A default worked out rather than fixed -- see PlayerTypeDefault().
		int (*defaultOf)() = nullptr;
		// Whether it means anything just now, for one that only does with
		// another's choice; always, with none.
		bool (*available)() = nullptr;
		// Its choices are steps along a scale, least first.
		bool slider = false;
	};

	// FSR's sharpness, in percent, as the steps of its slider.
	std::vector<std::string> FSRSharpnessChoices()
	{
		std::vector<std::string> choices;
		for (int percent = 0; percent <= kFSRSharpnessMax; ++percent)
			choices.push_back(std::to_string(percent) + "%");
		return choices;
	}

	// The TV's volume, in percent, as the steps of its slider.
	std::vector<std::string> PercentChoices()
	{
		std::vector<std::string> choices;
		for (int percent = 0; percent <= 100; ++percent)
			choices.push_back(std::to_string(percent) + "%");
		return choices;
	}

	// A switch's two, as Dualscreen draws one.
	const std::vector<std::string> kOffOn = {"Off", "On"};

	// The order of CafeConsoleLanguage, named as Cemu's General settings
	// name them.
	const std::vector<std::string> kConsoleLanguages = {
		"Japanese", "English", "French", "German", "Italian", "Spanish",
		"Chinese", "Korean", "Dutch", "Portuguese", "Russian", "Taiwanese"};

	// What each of Dualscreen's players is to the game, in the order of
	// kPlayerTypeChoices: a Pro Controller, a Classic Controller Pro, or a Wii
	// Remote alone or with an attachment -- or nothing at all.
	const std::vector<std::string> kPlayerTypeChoices = {
		"Pro Controller", "Classic Controller", "Wii Remote", "Wii Remote + Nunchuk",
		"Wii Remote + Classic Controller", "None"};
	constexpr int kPlayerTypeNone = 5;

	// The DualScreen controller for `player` (0 for Player 1), which is the
	// one the shell feeds that player's pad through.
	std::shared_ptr<ControllerBase> DualscreenPlayerController(int player)
	{
		const auto provider = InputManager::instance().get_api_provider(InputAPI::DualScreen);
		if (!provider)
			return {};
		const std::string uuid = DualScreenController::uuid_for(player);
		for (const auto& controller : provider->get_controllers())
		{
			if (controller->uuid() == uuid)
				return controller;
		}
		return {};
	}

	// A player unplugged because nothing is feeding it: its slot, and what it
	// was, to plug it back in as when something does again. What a game is
	// told its type is while it is out, and what a change of type changes.
	struct Unplugged
	{
		size_t slot;
		int type;
	};
	std::array<std::optional<Unplugged>, ds::kExternalPlayers> s_unplugged;

	// Which of Cemu's controller slots `player` is: the one its DualScreen
	// controller is assigned to, or the slot after the GamePad's by number.
	size_t SlotForPlayer(int player)
	{
		if (s_unplugged[player])
			return s_unplugged[player]->slot;
		auto& input = InputManager::instance();
		const std::string uuid = DualScreenController::uuid_for(player);
		for (size_t slot = 0; slot < InputManager::kMaxController; ++slot)
		{
			const auto emulated = input.get_controller(slot);
			if (!emulated)
				continue;
			for (const auto& controller : emulated->get_controllers())
			{
				if (controller->api() == InputAPI::DualScreen && controller->uuid() == uuid)
					return slot;
			}
		}
		return std::min<size_t>(player + 1, InputManager::kMaxController - 1);
	}

	int PlayerType(int player)
	{
		if (s_unplugged[player])
			return s_unplugged[player]->type;
		const auto emulated = InputManager::instance().get_controller(SlotForPlayer(player));
		if (!emulated)
			return kPlayerTypeNone;
		switch (emulated->type())
		{
		case EmulatedController::Type::Pro: return 0;
		case EmulatedController::Type::Classic: return 1;
		case EmulatedController::Type::Wiimote:
			switch (std::static_pointer_cast<WiimoteController>(emulated)->get_device_type())
			{
			case kWAPDevFreestyle:
			case kWAPDevMPLSFreeStyle: return 3;
			case kWAPDevClassic:
			case kWAPDevMPLSClassic: return 4;
			default: return 2;
			}
		default: return -1;  // the GamePad's slot: not a player's to say
		}
	}

	// Made what the game's controls want for the session -- never saved over
	// the controller profiles, so Cemu on its own is as it was. A slot that is
	// already that keeps its own mapping; a new one gets the default mapping
	// for whatever feeds it, as a fresh Cemu does.
	void PlugInPlayer(int player, size_t slot, int choice);
	bool FedOnlyByPlayer(size_t slot, int player);

	// What the shell last said it is feeding -- see MatchPlayersFed() -- so a
	// player made a type afterwards is only plugged in if someone is holding it.
	std::array<bool, ds::kExternalPlayers> s_fed{};
	bool s_fedKnown = false;

	bool FedByRealWiimote(int player);

	void SetPlayerType(int player, int choice)
	{
		// A real Wii Remote is what is plugged into it, and nothing else.
		if (FedByRealWiimote(player))
		{
			cemuLog_log(LogType::Force, "Dualscreen: Player {} is a real Wii Remote, which is what is plugged into it",
						player + 1);
			return;
		}
		// Out for now: what it comes back as.
		if (s_unplugged[player])
		{
			s_unplugged[player]->type = choice;
			return;
		}
		const size_t slot = SlotForPlayer(player);
		// Nothing feeding it: kept as this type for when something does, but
		// not plugged in. Otherwise a game's four players made Wii Remotes
		// with one controller held are four Wii Remotes the game sees as
		// connected, since the shell's word that three of them are empty came
		// before they existed and is not said again. A slot with a pad of this
		// machine's in it is that pad's to say, so it is plugged in as asked.
		const bool emptySlot = !InputManager::instance().get_controller(slot);
		if (choice != kPlayerTypeNone && s_fedKnown && !s_fed[player] &&
			(emptySlot || FedOnlyByPlayer(slot, player)))
		{
			s_unplugged[player] = Unplugged{slot, choice};
			if (!emptySlot)
				InputManager::instance().delete_controller(slot);
			cemuLog_log(LogType::Force, "Dualscreen: nothing is feeding Player {}, so it stays unplugged as a {}",
						player + 1, kPlayerTypeChoices[choice]);
			return;
		}
		PlugInPlayer(player, slot, choice);
	}

	void PlugInPlayer(int player, size_t slot, int choice)
	{
		auto& input = InputManager::instance();
		if (choice == kPlayerTypeNone)
		{
			input.delete_controller(slot);
			return;
		}
		const auto type = choice == 0   ? EmulatedController::Type::Pro
						  : choice == 1 ? EmulatedController::Type::Classic
										: EmulatedController::Type::Wiimote;
		const auto previous = input.get_controller(slot);
		std::vector<std::shared_ptr<ControllerBase>> feeding;
		if (previous)
			feeding = previous->get_controllers();
		// A real Wii Remote that was here is Cemu's own, and Dualscreen's
		// pad takes its place.
		std::erase_if(feeding, [](const auto& controller) { return controller->api() == InputAPI::Wiimote; });
		if (feeding.empty())
		{
			if (auto own = DualscreenPlayerController(player))
				feeding.push_back(own);
		}
		auto emulated = ControllerFactory::CreateEmulatedController(slot, type);
		for (const auto& controller : feeding)
		{
			emulated->add_controller(controller);
			emulated->set_default_mapping(controller);
		}
		if (type == EmulatedController::Type::Wiimote)
		{
			std::static_pointer_cast<WiimoteController>(emulated)->set_device_type(
				choice == 3 ? kWAPDevFreestyle : choice == 4 ? kWAPDevClassic : kWAPDevCore);
		}
		if (const auto wpad = std::dynamic_pointer_cast<WPADController>(emulated))
		{
			// Read as what it now is -- a Nunchuk's stick and buttons are not
			// in a bare remote's report -- until the game asks for another.
			wpad->set_data_format(wpad->get_default_data_format());
			// One swapped for another in the same slot is unplugged and
			// plugged back in, as a real one would be. Otherwise the game,
			// which never heard the old one go, keeps reading the new one in
			// the format it asked the old one for, or not at all -- the
			// controller that did nothing once its type was changed.
			if (previous)
				wpad->m_status = WPADController::ConnectCallbackStatus::ReportDisconnect;
		}
		// On the player's own channel, whichever comes back first: a game
		// numbers its players by channel, not by Cemu's slots.
		input.set_controller(emulated, static_cast<size_t>(player));
		cemuLog_log(LogType::Force, "Dualscreen: Player {} is now a {}", player + 1, kPlayerTypeChoices[choice]);
	}

	// What each player was when Cemu started -- its controller profiles, or
	// the game profile's -- which a game Dualscreen has kept no choice for
	// goes back to, so one game's never carries into the next.
	int PlayerTypeDefault(int player)
	{
		static std::array<int, 4> s_started{-2, -2, -2, -2};
		if (s_started[player] == -2)
			s_started[player] = PlayerType(player);
		return s_started[player];
	}

	// Whether a slot is fed by `player`'s DualScreen controller and nothing
	// else -- the only kind unplugged when it goes quiet: one with a pad of
	// this machine's in it is that pad's to say.
	bool FedOnlyByPlayer(size_t slot, int player)
	{
		const auto emulated = InputManager::instance().get_controller(slot);
		if (!emulated || emulated->type() == EmulatedController::Type::VPAD || emulated->get_controllers().empty())
			return false;
		const std::string uuid = DualScreenController::uuid_for(player);
		for (const auto& controller : emulated->get_controllers())
		{
			if (controller->api() != InputAPI::DualScreen || controller->uuid() != uuid)
				return false;
		}
		return true;
	}

	// The game's controllers made to match what the shell is feeding: a player
	// nothing feeds is unplugged, so the game sees only controllers someone is
	// holding, and plugged back in, as the type it was, when one is. With no
	// shell left, every one goes back as it was.
	void MatchPlayersFed(const std::array<bool, ds::kExternalPlayers>& fed, bool attached)
	{
		auto& input = InputManager::instance();
		s_fed = fed;
		s_fedKnown = attached;
		for (int player = 0; player < ds::kExternalPlayers; ++player)
		{
			if (FedByRealWiimote(player))
				continue;
			const bool wanted = !attached || fed[player];
			if (wanted && s_unplugged[player])
			{
				const Unplugged was = *s_unplugged[player];
				s_unplugged[player].reset();
				if (was.type != kPlayerTypeNone)
				{
					PlugInPlayer(player, was.slot, was.type);
					cemuLog_log(LogType::Force, "Dualscreen: Player {} is back, as a {}", player + 1,
								kPlayerTypeChoices[was.type]);
				}
			}
			else if (!wanted && !s_unplugged[player])
			{
				const size_t slot = SlotForPlayer(player);
				if (!FedOnlyByPlayer(slot, player))
					continue;
				const int type = PlayerType(player);
				if (type < 0)
					continue;
				s_unplugged[player] = Unplugged{slot, type};
				input.delete_controller(slot);
				cemuLog_log(LogType::Force, "Dualscreen: nothing is feeding Player {}, so it is unplugged",
							player + 1);
			}
		}
	}

	// The GamePad unplugged for Dualscreen, to play with a Pro Controller
	// alone: the controller that was in its slot, to plug back in as it was.
	// Never saved over the controller profiles.
	EmulatedControllerPtr s_unpluggedGamePad;

	int GamePadState() { return s_unpluggedGamePad ? 1 : 0; }

	void SetGamePadState(int choice)
	{
		auto& input = InputManager::instance();
		if (choice == 1 && !s_unpluggedGamePad)
		{
			for (size_t slot = 0; slot < InputManager::kMaxController; ++slot)
			{
				const auto emulated = input.get_controller(slot);
				if (!emulated || emulated->type() != EmulatedController::Type::VPAD)
					continue;
				s_unpluggedGamePad = input.delete_controller(slot);
				cemuLog_log(LogType::Force, "Dualscreen: the GamePad is unplugged");
				return;
			}
		}
		else if (choice == 0 && s_unpluggedGamePad)
		{
			input.set_controller(s_unpluggedGamePad);
			s_unpluggedGamePad.reset();
			cemuLog_log(LogType::Force, "Dualscreen: the GamePad is plugged back in");
		}
	}

	template<int Player> int GetPlayerType() { return PlayerType(Player); }
	template<int Player> void SetPlayerTypeOf(int choice) { SetPlayerType(Player, choice); }
	template<int Player> int PlayerTypeDefaultOf() { return PlayerTypeDefault(Player); }

	// This game's profile, read afresh: the Game Profile window may have
	// changed it since.
	std::optional<GameProfile> RunningGameProfile()
	{
		if (!CafeSystem::IsTitleRunning())
			return std::nullopt;
		GameProfile profile;
		profile.Load(CafeSystem::GetForegroundTitleId());
		return profile;
	}

	const std::vector<Option>& Options()
	{
		static const std::vector<Option> s_options = {
			// The order of Cemu's UpscalingFilter.
			{"upscale_filter", "Upscaling", {"Bilinear", "Bicubic", "Hermite", "Nearest neighbor", "AMD FSR"},
			 []() { return (int)GetConfig().upscale_filter.GetValue(); },
			 [](int choice) { GetConfig().upscale_filter = choice; }, kBicubicFilter},
			// Right under it, for FSR alone. Not "fsr_sharpness", which a
			// nightly sent in tenths and Dualscreen may have kept per game.
			{"fsr_sharpness_percent", "FSR Sharpness", FSRSharpnessChoices(),
			 []() { return (int)GetConfig().fsr_sharpness.GetValue(); },
			 [](int choice) { GetConfig().fsr_sharpness = choice; }, kFSRSharpnessDefault, false, nullptr,
			 []() { return GetConfig().upscale_filter.GetValue() == kFSRFilter; }, true},
			// The order of Cemu's FullscreenScaling.
			{"fullscreen_scaling", "Aspect Ratio", {"Original", "Stretched"},
			 []() { return (int)GetConfig().fullscreen_scaling.GetValue(); },
			 [](int choice) { GetConfig().fullscreen_scaling = choice; }, kKeepAspectRatio},
			// Cemu's overlay is a position and a tick for each line; these
			// are the few combinations worth stepping through, in the corner
			// it was last put in, or the top left.
			{"performance_overlay", "Performance Overlay",
			 {"Off", "Frame rate", "Frame rate and CPU", "Everything"},
			 []() {
				 const auto& overlay = GetConfig().overlay;
				 if (overlay.position == ScreenPosition::kDisabled)
					 return 0;
				 if (overlay.ram_usage || overlay.vram_usage)
					 return 3;
				 return overlay.cpu_usage ? 2 : 1;
			 },
			 [](int choice) {
				 auto& overlay = GetConfig().overlay;
				 if (choice == 0)
				 {
					 overlay.position = ScreenPosition::kDisabled;
					 return;
				 }
				 if (overlay.position == ScreenPosition::kDisabled)
					 overlay.position = ScreenPosition::kTopLeft;
				 overlay.fps = true;
				 overlay.cpu_usage = choice >= 2;
				 overlay.ram_usage = choice >= 3;
				 overlay.vram_usage = choice >= 3;
			 }, 0},
			// The TV's sound, as Cemu's Audio settings offer it: Dualscreen
			// keeps it in its own Settings, for every game alike, and tells it
			// here. Read as a game starts, which opens the TV's device.
			{"tv_channels", "TV audio", {"Mono", "Stereo", "Surround"},
			 []() { return (int)GetConfig().tv_channels; },
			 [](int choice) { GetConfig().tv_channels = (AudioChannels)choice; }, kStereo},
			// The rest of Cemu's own settings that Dualscreen keeps in its
			// Settings, under Wii U, the same for every game -- like TV audio
			// -- and tells it here. Dualscreen keeps them out of a game's
			// Options.
			//
			// The language games are told the console is set to: read as a
			// game starts, as from Cemu's General settings.
			{"console_language", "Console Language", kConsoleLanguages,
			 []() { return (int)GetConfig().console_language.GetValue(); },
			 [](int choice) { GetConfig().console_language = (CafeConsoleLanguage)choice; }, 1},
			// At once, as Cemu's Audio settings' slider does.
			{"tv_volume", "TV Volume", PercentChoices(),
			 []() { return std::clamp((int)GetConfig().tv_volume, 0, 100); },
			 [](int choice) {
				 GetConfig().tv_volume = choice;
				 if (g_tvAudio)
					 g_tvAudio->SetVolume(choice);
			 }, 50, false, nullptr, nullptr, true},
			// Vulkan only, as Cemu's Graphics settings say.
			{"async_compile", "Async Shader Compile", kOffOn,
			 []() { return GetConfig().async_compile.GetValue() ? 1 : 0; },
			 [](int choice) { GetConfig().async_compile = choice == 1; }, 1},
			// The console's sound as a game boots.
			{"play_boot_sound", "Intro Sound", kOffOn,
			 []() { return GetConfig().play_boot_sound.GetValue() ? 1 : 0; },
			 [](int choice) { GetConfig().play_boot_sound = choice == 1; }, 0},
			// Cemu's Notifications: what it says in the corner of the game.
			{"notify_controller_profiles", "Controller Profiles", kOffOn,
			 []() { return GetConfig().notification.controller_profiles ? 1 : 0; },
			 [](int choice) { GetConfig().notification.controller_profiles = choice == 1; }, 1},
			{"notify_controller_battery", "Low Controller Battery", kOffOn,
			 []() { return GetConfig().notification.controller_battery ? 1 : 0; },
			 [](int choice) { GetConfig().notification.controller_battery = choice == 1; }, 0},
			{"notify_shader_compiling", "Shader Compiling", kOffOn,
			 []() { return GetConfig().notification.shader_compiling ? 1 : 0; },
			 [](int choice) { GetConfig().notification.shader_compiling = choice == 1; }, 1},
			{"notify_friends", "Friend List", kOffOn,
			 []() { return GetConfig().notification.friends ? 1 : 0; },
			 [](int choice) { GetConfig().notification.friends = choice == 1; }, 1},
			// As the Game Profile window offers it, less the interpreter,
			// which is for debugging.
			{"cpu_mode", "CPU Mode", {"Auto", "Multi-core", "Single-core"},
			 []() {
				 const auto profile = RunningGameProfile();
				 if (!profile)
					 return -1;
				 const auto& mode = profile->GetCPUMode();
				 if (!mode || *mode == CPUMode::Auto)
					 return 0;
				 if (*mode == CPUMode::MulticoreRecompiler || *mode == CPUMode::DualcoreRecompiler)
					 return 1;
				 return *mode == CPUMode::SinglecoreRecompiler ? 2 : -1;
			 },
			 [](int choice) {
				 auto profile = RunningGameProfile();
				 if (!profile)
					 return;
				 profile->SetCPUMode(choice == 1   ? CPUMode::MulticoreRecompiler
									 : choice == 2 ? CPUMode::SinglecoreRecompiler
												   : CPUMode::Auto);
				 profile->Save(CafeSystem::GetForegroundTitleId());
			 },
			 -1, true},
			// The game's other controllers, each one's type as this game wants
			// it, kept for the game by Dualscreen.
			// Whether the game has its GamePad: Dualscreen unplugs it to
			// play with a Pro Controller alone, and keeps that per game.
			{"gamepad_connected", "GamePad", {"Connected", "Disconnected"}, &GamePadState, &SetGamePadState},
			{"player1_type", "Player 1 Controller", kPlayerTypeChoices, &GetPlayerType<0>, &SetPlayerTypeOf<0>,
			 -1, false, &PlayerTypeDefaultOf<0>},
			{"player2_type", "Player 2 Controller", kPlayerTypeChoices, &GetPlayerType<1>, &SetPlayerTypeOf<1>,
			 -1, false, &PlayerTypeDefaultOf<1>},
			{"player3_type", "Player 3 Controller", kPlayerTypeChoices, &GetPlayerType<2>, &SetPlayerTypeOf<2>,
			 -1, false, &PlayerTypeDefaultOf<2>},
			{"player4_type", "Player 4 Controller", kPlayerTypeChoices, &GetPlayerType<3>, &SetPlayerTypeOf<3>,
			 -1, false, &PlayerTypeDefaultOf<3>},
		};
		return s_options;
	}

	std::vector<ds::ExternalOption> ListOptions()
	{
		std::vector<ds::ExternalOption> list;
		for (const Option& option : Options())
		{
			ds::ExternalOption entry;
			entry.id = option.id;
			entry.label = option.label;
			entry.choices = option.choices;
			// One about the running game has nothing to say without one.
			if (option.restartNeeded && !CafeSystem::IsTitleRunning())
				continue;
			const int at = option.get();
			entry.active = at >= 0 && at < (int)option.choices.size() ? at : -1;
			entry.default_choice = option.defaultOf ? option.defaultOf() : option.defaultChoice;
			entry.restart_needed = option.restartNeeded;
			entry.available = !option.available || option.available();
			entry.slider = option.slider;
			list.push_back(std::move(entry));
		}
		return list;
	}

	bool ApplyOption(const std::string& id, int choice)
	{
		for (const Option& option : Options())
		{
			if (id != option.id)
				continue;
			if (choice < 0 || choice >= (int)option.choices.size() || choice == option.get())
				return false;
			option.set(choice);
			cemuLog_log(LogType::Force, "Dualscreen: {}: {}", option.label, option.choices[choice]);
			return true;
		}
		cemuLog_log(LogType::Force, "Dualscreen: no option {} to change", id);
		return false;
	}

	// What dropping an amiibo's file on the window does: held to the
	// GamePad for a moment, and added to Cemu's recent ones.
	ds::ExternalAmiiboResult ScanAmiibo(MainWindow* window, const std::string& path,bool physical)
	{
		if (!CafeSystem::IsTitleRunning())
			return ds::ExternalAmiiboResult::NoGame;
		// Which of the game's NFC libraries is listening says what a file
		// that will not scan means: an amiibo is only checked as one by
		// nn_nfp, and without it a file is tried as the plain NFC tag a few
		// games read themselves -- which no amiibo is.
		const bool amiiboListening = nnNfp_isInitialized();
		const bool nfcListening = nfc::NFCIsInit(0);
		uint32 error = NFC_TOUCH_TAG_ERROR_NONE;
		if (!nfc::TouchTagFromFile(_utf8ToPath(path), &error,physical))
		{
			cemuLog_log(LogType::Force, "Dualscreen: could not scan {} as an amiibo (amiibo {}, NFC {})", path,
						amiiboListening ? "listening" : "not listening", nfcListening ? "listening" : "not listening");
			if (error == NFC_TOUCH_TAG_ERROR_NO_ACCESS)
				return ds::ExternalAmiiboResult::CannotOpen;
			if (amiiboListening)
				return ds::ExternalAmiiboResult::NotAnAmiibo;
			return nfcListening ? ds::ExternalAmiiboResult::NotItsKind : ds::ExternalAmiiboResult::NotReading;
		}
		cemuLog_log(LogType::Force, "Dualscreen: scanned the amiibo {}", path);
		GetWxGUIConfig().AddRecentNfcFile(path);
		window->UpdateNFCMenu();
		return ds::ExternalAmiiboResult::Scanned;
	}

	// Real Wii Remotes, read by Cemu itself over Bluetooth -- see
	// ds::kExternalFeatureRealWiimotes. Dualscreen lines them up with every
	// other controller and says which player each one is; Cemu plugs that
	// remote into the player itself, so the game has its pointer and its
	// MotionPlus, which no pad Dualscreen passes on has. Looked at on a timer,
	// on the UI thread like the rest of these.
#if defined(SUPPORTS_WIIMOTE)
	// Each remote's id for Dualscreen, by its index in Cemu's provider: a new
	// one each time a remote connects there, 0 while none is.
	std::vector<uint32_t> s_wiimoteIds;
	uint32_t s_nextWiimoteId = 1;
	// The remote each player is, and what type it was plugged in as -- to
	// plug it in again when what is plugged into the remote changes.
	struct RealWiimoteFeed
	{
		uint32_t id = 0;
		size_t index = 0;
		int type = -1;
		bool motionPlus = false;
	};
	std::array<RealWiimoteFeed, ds::kExternalPlayers> s_realFeeds{};

	std::shared_ptr<WiimoteControllerProvider> WiimoteProvider()
	{
		return std::dynamic_pointer_cast<WiimoteControllerProvider>(
			InputManager::instance().get_api_provider(InputAPI::Wiimote));
	}

	// The player type a remote is, by what is plugged into it, in the order
	// of kPlayerTypeChoices.
	int RealWiimoteType(const ds::ExternalRealWiimote& wiimote)
	{
		switch (wiimote.attachment)
		{
		case ds::ExternalRealWiimote::Attachment::Nunchuk: return 3;
		case ds::ExternalRealWiimote::Attachment::Classic: return 4;
		default: return 2;
		}
	}

	// Every remote connected now, with its index in the provider.
	std::vector<std::pair<ds::ExternalRealWiimote, size_t>> ReadRealWiimotes()
	{
		std::vector<std::pair<ds::ExternalRealWiimote, size_t>> wiimotes;
		const auto provider = WiimoteProvider();
		if (!provider)
			return wiimotes;
		for (size_t index = 0; provider->is_registered_device(index); ++index)
		{
			if (s_wiimoteIds.size() <= index)
				s_wiimoteIds.resize(index + 1, 0);
			if (!provider->is_connected(index))
			{
				if (s_wiimoteIds[index] != 0)
					cemuLog_log(LogType::Force, "Dualscreen: a real Wii Remote went away");
				s_wiimoteIds[index] = 0;
				continue;
			}
			if (s_wiimoteIds[index] == 0)
			{
				s_wiimoteIds[index] = s_nextWiimoteId++;
				cemuLog_log(LogType::Force, "Dualscreen: a real Wii Remote connected");
			}
			const auto state = provider->get_state(index);
			ds::ExternalRealWiimote wiimote;
			wiimote.id = s_wiimoteIds[index];
			wiimote.motion_plus = state.m_motion_plus.has_value();
			static constexpr std::pair<int, ds::ExternalButton> kButtons[] = {
				{kWiimoteButton_Left, ds::ExternalButton::RemoteLeft},
				{kWiimoteButton_Right, ds::ExternalButton::RemoteRight},
				{kWiimoteButton_Down, ds::ExternalButton::RemoteDown},
				{kWiimoteButton_Up, ds::ExternalButton::RemoteUp},
				{kWiimoteButton_Plus, ds::ExternalButton::RemotePlus},
				{kWiimoteButton_Two, ds::ExternalButton::Two},
				{kWiimoteButton_One, ds::ExternalButton::One},
				{kWiimoteButton_B, ds::ExternalButton::RemoteB},
				{kWiimoteButton_A, ds::ExternalButton::RemoteA},
				{kWiimoteButton_Minus, ds::ExternalButton::RemoteMinus},
				{kWiimoteButton_Home, ds::ExternalButton::RemoteHome},
			};
			for (const auto& [bit, button] : kButtons)
			{
				if (state.buttons & (1u << bit))
					wiimote.buttons |= 1u << static_cast<unsigned>(button);
			}
			if (std::holds_alternative<NunchuckData>(state.m_extension))
			{
				const auto& nunchuk = std::get<NunchuckData>(state.m_extension);
				wiimote.attachment = ds::ExternalRealWiimote::Attachment::Nunchuk;
				if (nunchuk.c)
					wiimote.buttons |= 1u << static_cast<unsigned>(ds::ExternalButton::NunchukC);
				if (nunchuk.z)
					wiimote.buttons |= 1u << static_cast<unsigned>(ds::ExternalButton::NunchukZ);
				wiimote.stick_x = (int16_t)(std::clamp(nunchuk.axis.x, -1.0f, 1.0f) * 32767.0f);
				wiimote.stick_y = (int16_t)(std::clamp(-nunchuk.axis.y, -1.0f, 1.0f) * 32767.0f);
			}
			else if (std::holds_alternative<ClassicData>(state.m_extension))
			{
				wiimote.attachment = ds::ExternalRealWiimote::Attachment::Classic;
			}
			wiimotes.emplace_back(wiimote, index);
		}
		return wiimotes;
	}

	bool FedByRealWiimote(int player) { return s_realFeeds[player].id != 0; }

	// Remote `index` plugged into `player` as what is plugged into it --
	// Cemu's own reading of it, its pointer and motion with it -- in place of
	// Dualscreen's pad. HOME is left out: on a remote it opens Dualscreen's
	// menu, as on any controller.
	void PlugInRealWiimote(int player, size_t index, const ds::ExternalRealWiimote& wiimote)
	{
		auto& input = InputManager::instance();
		const size_t slot = SlotForPlayer(player);
		s_unplugged[player].reset();
		const int type = RealWiimoteType(wiimote);
		auto native = std::make_shared<NativeWiimoteController>(index);
		auto emulated = std::static_pointer_cast<WiimoteController>(
			ControllerFactory::CreateEmulatedController(slot, EmulatedController::Type::Wiimote));
		emulated->add_controller(native);
		emulated->set_default_mapping(native);
		emulated->delete_mapping(WiimoteController::kButtonId_Home);
		WPADDeviceType device = type == 3 ? kWAPDevFreestyle : type == 4 ? kWAPDevClassic : kWAPDevCore;
		if (wiimote.motion_plus)
			device = type == 3 ? kWAPDevMPLSFreeStyle : type == 4 ? kWAPDevMPLSClassic : kWAPDevMPLS;
		emulated->set_device_type(device);
		emulated->set_data_format(emulated->get_default_data_format());
		if (input.get_controller(slot))
			emulated->m_status = WPADController::ConnectCallbackStatus::ReportDisconnect;
		input.set_controller(emulated, static_cast<size_t>(player));
		native->set_player_index(player);
		s_realFeeds[player] = RealWiimoteFeed{wiimote.id, index, type, wiimote.motion_plus};
		cemuLog_log(LogType::Force, "Dualscreen: Player {} is now a real {}{}", player + 1, kPlayerTypeChoices[type],
					wiimote.motion_plus ? " with MotionPlus" : "");
	}

	// The player's real remote taken out: Dualscreen's pad feeds it again,
	// as the type the remote was, or it is unplugged when nothing does.
	void UnplugRealWiimote(int player)
	{
		const int type = s_realFeeds[player].type;
		s_realFeeds[player] = RealWiimoteFeed{};
		const size_t slot = SlotForPlayer(player);
		PlugInPlayer(player, slot, type < 0 ? 2 : type);
		if (s_fedKnown && !s_fed[player] && FedOnlyByPlayer(slot, player))
		{
			s_unplugged[player] = Unplugged{slot, type < 0 ? 2 : type};
			InputManager::instance().delete_controller(slot);
		}
		cemuLog_log(LogType::Force, "Dualscreen: Player {} is no longer a real Wii Remote", player + 1);
	}

	// What the timer does: tells Dualscreen the remotes, and plugs each
	// player's into it. Returns whether any player's type changed.
	bool MatchRealWiimotes()
	{
		auto& session = DualscreenSession::instance();
		const auto wiimotes = ReadRealWiimotes();
		std::vector<ds::ExternalRealWiimote> said;
		for (const auto& [wiimote, index] : wiimotes)
			said.push_back(wiimote);
		session.SendRealWiimotes(said);
		const auto wanted = session.RealWiimotePlayers();
		bool changed = false;
		for (int player = 0; player < ds::kExternalPlayers; ++player)
		{
			const auto found = std::find_if(wiimotes.begin(), wiimotes.end(),
											[&](const auto& each) { return wanted[player] != 0 && each.first.id == wanted[player]; });
			RealWiimoteFeed& feed = s_realFeeds[player];
			if (found == wiimotes.end())
			{
				if (feed.id != 0)
				{
					UnplugRealWiimote(player);
					changed = true;
				}
				continue;
			}
			if (feed.id != found->first.id || feed.index != found->second || feed.type != RealWiimoteType(found->first) ||
				feed.motionPlus != found->first.motion_plus)
			{
				PlugInRealWiimote(player, found->second, found->first);
				changed = true;
			}
		}
		return changed;
	}
#else
	bool FedByRealWiimote(int) { return false; }
	bool MatchRealWiimotes() { return false; }
#endif

	wxTimer* s_wiimoteTimer = nullptr;

	void Answer(MainWindow* window)
	{
		auto& session = DualscreenSession::instance();

		bool packsWanted = session.TakeGraphicPacksWanted();
		bool packsChanged = false;
		for (ds::ExternalGraphicPackChange change; session.TakeGraphicPackChange(change);)
		{
			packsChanged = Apply(change) || packsChanged;
			// Answered with the whole list, which a preset can change more
			// of than itself: its conditions show and hide others.
			packsWanted = true;
		}
		if (packsChanged)
			GraphicPacksWindow2::SaveStateToConfig();
		if (packsWanted)
			session.SendGraphicPacks(ListForRunningGame());

		bool optionsWanted = session.TakeOptionsWanted();
		bool optionsChanged = false;
		std::string id;
		for (int choice = 0; session.TakeOptionChange(id, choice);)
		{
			optionsChanged = ApplyOption(id, choice) || optionsChanged;
			optionsWanted = true;
		}
		if (optionsChanged)
			GetConfigHandle().Save();
		if (optionsWanted)
			session.SendOptions(ListOptions());

		bool physical=false;
        for (std::string path; session.TakeAmiiboScan(path,physical);)
			session.SendAmiiboResult(ScanAmiibo(window, path,physical));

		std::array<bool, ds::kExternalPlayers> fed{};
		bool attached = false;
		if (session.TakePlayersFed(fed, attached))
		{
			MatchPlayersFed(fed, attached);
			// With no shell left, the GamePad goes back too.
			if (!attached)
				SetGamePadState(0);
		}
	}
}

void DualscreenRequests_Install(MainWindow* window)
{
	DualscreenSession::instance().SetRequestHandler(
		[window]() { window->CallAfter([window]() { Answer(window); }); });
	// Real Wii Remotes: what they press is said to Dualscreen as it happens,
	// for its menus and Controls, so this looks often.
	if (!s_wiimoteTimer)
	{
		s_wiimoteTimer = new wxTimer(window);
		window->Bind(wxEVT_TIMER, [](wxTimerEvent&) {
			if (!DualscreenSession::instance().IsRunning())
				return;
			// A player's type changed with what is plugged into its remote:
			// Dualscreen's Controls say what each player is.
			if (MatchRealWiimotes())
				DualscreenSession::instance().SendOptions(ListOptions());
		}, s_wiimoteTimer->GetId());
		s_wiimoteTimer->Start(16);
	}
}

void DualscreenRequests_Uninstall()
{
	DualscreenSession::instance().SetRequestHandler(nullptr);
	if (s_wiimoteTimer)
	{
		s_wiimoteTimer->Stop();
		delete s_wiimoteTimer;
		s_wiimoteTimer = nullptr;
	}
}
