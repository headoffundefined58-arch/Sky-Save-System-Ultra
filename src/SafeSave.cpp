#include "PCH.h"

#include "Ini.h"
#include "Notify.h"
#include "SafeSave.h"
#include "SaveGuard.h"

#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace S3U::SafeSave
{
	namespace
	{
		using Clock = std::chrono::steady_clock;

		constexpr std::string_view kManualPrefix{ "SSS-Ultra-Save-" };
		constexpr std::string_view kAutoPrefix{ "SSS-Ultra-Auto" };

		Status                       s_status;
		std::mutex                   s_statusLock;
		std::vector<std::string>     s_lastReasons;
		Clock::time_point            s_lastLoad{};
		Clock::time_point            s_lastNotify{};
		std::atomic_bool             s_installed{ false };
		std::atomic_uint64_t         s_fallbackCounter{ 0 };

		// The engine may keep the file-name pointer until the async save thread
		// has consumed it.  A deque never invalidates references to elements
		// already in it, so keeping the names alive for the whole session is
		// both safe and cheaper than guessing when the write finished.
		std::deque<std::string>      s_namePool;
		std::mutex                   s_nameLock;

		using SaveImpl_t = bool (*)(RE::BGSSaveLoadManager*,
			std::int32_t,
			std::uint32_t,
			const char*);

		// write_call returns the original callee address, not an ID.  Keep it
		// as a plain address and cast only at the call boundary.
		std::uintptr_t s_originalSaveImpl{ 0 };

		SaveImpl_t OriginalSaveImpl()
		{
			return reinterpret_cast<SaveImpl_t>(s_originalSaveImpl);
		}

		std::string ToLower(std::string_view a_text)
		{
			std::string out;
			out.reserve(a_text.size());
			for (const char c : a_text) {
				out.push_back(static_cast<char>(
					std::tolower(static_cast<unsigned char>(c))));
			}
			return out;
		}

		std::string Utf8Stem(const std::filesystem::path& a_path)
		{
			const auto u8 = a_path.stem().u8string();
			return std::string{ reinterpret_cast<const char*>(u8.data()), u8.size() };
		}

		std::string SanitizeBase(const char* a_name)
		{
			if (a_name == nullptr || a_name[0] == '\0') {
				return "Save";
			}

			std::filesystem::path p{ a_name };
			auto                  stem = Utf8Stem(p);
			if (stem.empty()) {
				stem = "Save";
			}

			for (char& c : stem) {
				const unsigned char u = static_cast<unsigned char>(c);
				if (u < 0x20 || c == '<' || c == '>' || c == ':' || c == '"' ||
				    c == '/' || c == '\\' || c == '|' || c == '?' || c == '*') {
					c = '_';
				}
			}
			return stem;
		}

		bool IsAutoName(std::string_view a_name)
		{
			const auto lower = ToLower(a_name);
			return lower.rfind("auto", 0) == 0;
		}

		std::optional<std::uint64_t> ParseSlot(std::string_view a_stem,
			std::string_view                                a_prefix)
		{
			if (!a_stem.starts_with(a_prefix)) {
				return std::nullopt;
			}
			const auto digits = a_stem.substr(a_prefix.size());
			if (digits.empty()) {
				return std::nullopt;
			}

			std::uint64_t value = 0;
			const auto    result = std::from_chars(
				digits.data(), digits.data() + digits.size(), value);
			if (result.ec != std::errc{} || result.ptr != digits.data() + digits.size()) {
				return std::nullopt;
			}
			return value;
		}

		std::uint64_t SlotFromName(std::string_view a_name)
		{
			if (auto manual = ParseSlot(a_name, kManualPrefix)) {
				return *manual;
			}
			// "SSS-Ultra-Auto1" has no trailing dash; parse the decimal tail.
			if (a_name.starts_with(kAutoPrefix)) {
				std::uint64_t value = 0;
				const auto    tail = a_name.substr(kAutoPrefix.size());
				const auto    result = std::from_chars(
					tail.data(), tail.data() + tail.size(), value);
				if (result.ec == std::errc{} && result.ptr == tail.data() + tail.size()) {
					return value;
				}
			}
			return 0;
		}

		std::string FormatSlot(std::string_view a_prefix, std::uint64_t a_slot)
		{
			char buffer[96]{};
			std::snprintf(buffer, sizeof(buffer), "%.*s%04llu",
				static_cast<int>(a_prefix.size()), a_prefix.data(),
				static_cast<unsigned long long>(a_slot));
			return buffer;
		}

		std::string FallbackName(std::string_view a_prefix)
		{
			const auto ticks = static_cast<unsigned long long>(
				std::chrono::duration_cast<std::chrono::nanoseconds>(
					Clock::now().time_since_epoch()).count());
			const auto seq = static_cast<unsigned long long>(s_fallbackCounter.fetch_add(1) + 1);
			char       buffer[128]{};
			std::snprintf(buffer, sizeof(buffer), "%.*s%llu-%llu",
				static_cast<int>(a_prefix.size()), a_prefix.data(), ticks, seq);
			return buffer;
		}

		std::filesystem::path SaveDir()
		{
			const auto& fromGuard = Guard::Last().saveDir;
			if (!fromGuard.empty()) {
				return fromGuard;
			}
			if (!Ini::Get().saveDir.empty()) {
				return std::filesystem::path{ Ini::Get().saveDir };
			}
			return {};
		}

		bool FileExists(const std::filesystem::path& a_path)
		{
			std::error_code ec;
			return std::filesystem::is_regular_file(a_path, ec) && !ec;
		}

		bool NextManualName(std::string& a_out, std::string& a_reason)
		{
			const auto dir = SaveDir();
			if (dir.empty()) {
				a_out = FallbackName(kManualPrefix);
				return true;
			}

			std::uint64_t count   = 0;
			std::uint64_t maxSlot = 0;
			std::error_code iter;
			std::filesystem::directory_iterator it(dir, iter);
			if (!iter) {
				const auto end = std::filesystem::directory_iterator{};
				for (; it != end; it.increment(iter)) {
					if (iter) {
						break;
					}
					std::error_code ec;
					if (!it->is_regular_file(ec) || ec) {
						continue;
					}
					const auto stem = Utf8Stem(it->path());
					if (const auto slot = ParseSlot(stem, kManualPrefix)) {
						++count;
						maxSlot = std::max(maxSlot, *slot);
					}
				}
			}

			const auto cap = Ini::Get().manualSlotCount;
			if (cap > 0 && count >= static_cast<std::uint64_t>(cap)) {
				a_reason = "手动安全档已达上限（" + std::to_string(cap) +
				           "），请清理旧档；本插件不会覆盖或删除";
				return false;
			}

			for (std::uint64_t slot = maxSlot + 1; slot < maxSlot + 100000; ++slot) {
				auto name = FormatSlot(kManualPrefix, slot);
				if (!FileExists(dir / (name + ".ess")) &&
				    !FileExists(dir / (name + ".skse"))) {
					a_out = std::move(name);
					return true;
				}
			}

			a_out = FallbackName(kManualPrefix);
			return true;
		}

		bool NextAutoName(std::string& a_out, std::string&)
		{
			const auto dir = SaveDir();
			if (dir.empty()) {
				a_out = FallbackName(kAutoPrefix);
				return true;
			}

			auto count = Ini::Get().autoSlotCount;
			count = std::clamp(count, 1, 8);

			std::string    oldestName;
			std::filesystem::file_time_type oldestTime{};
			bool           haveOldest = false;

			for (int i = 1; i <= count; ++i) {
				auto name = FormatSlot(kAutoPrefix, static_cast<std::uint64_t>(i));
				// FormatSlot pads to four digits.  AUTO slots are intentionally
				// short, so trim the padding back off ("Auto0001" -> "Auto1").
				const auto digits = name.substr(kAutoPrefix.size());
				const auto first = digits.find_first_not_of('0');
				name = std::string{ kAutoPrefix } +
				       (first == std::string::npos ? "0" : digits.substr(first));

				const auto ess = dir / (name + ".ess");
				if (!FileExists(ess)) {
					a_out = std::move(name);
					return true;  // unused slot: never overwrite a populated one
				}

				std::error_code ec;
				const auto      stamp = std::filesystem::last_write_time(ess, ec);
				if (!ec && (!haveOldest || stamp < oldestTime)) {
					haveOldest = true;
					oldestTime = stamp;
					oldestName = name;
				}
			}

			if (haveOldest) {
				a_out = std::move(oldestName);
				return true;
			}

			a_out = std::string{ kAutoPrefix } + "1";
			return true;
		}

		bool ResolveTargetName(const char* a_fileName,
			std::string&                              a_out,
			std::string&                              a_reason)
		{
			const auto original = SanitizeBase(a_fileName);
			if (!Ini::Get().safeSaveEnabled) {
				a_out = original;
				return true;
			}
			return IsAutoName(original) ? NextAutoName(a_out, a_reason)
			                            : NextManualName(a_out, a_reason);
		}

		Clock::time_point LoadedAt()
		{
			std::lock_guard lock(s_statusLock);
			return s_lastLoad;
		}

		std::vector<std::string> UnsafeReasons()
		{
			std::vector<std::string> reasons;
			const auto&              cfg = Ini::Get();

			const auto now = Clock::now();
			const auto loaded = LoadedAt();
			if (loaded != Clock::time_point{} && cfg.postLoadCooldown > 0) {
				const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(
					now - loaded).count();
				if (seconds < cfg.postLoadCooldown) {
					reasons.push_back("载入后冷却中");
				}
			}

			auto* player = RE::PlayerCharacter::GetSingleton();
			if (player == nullptr) {
				reasons.push_back("玩家状态不可用");
				return reasons;
			}

			if (cfg.blockCombat) {
				if (player->IsInCombat()) {
					reasons.push_back("战斗中");
				}
				if (player->IsInKillMove()) {
					reasons.push_back("处决动画中");
				}
			}

			auto* state = player->AsActorState();
			if (cfg.blockBleedout) {
				if (player->IsDead() || (state != nullptr && state->IsBleedingOut())) {
					reasons.push_back("战败/倒地中");
				}
			}

			if (cfg.blockScenes) {
				const auto& flags = player->GetActorRuntimeData().boolFlags;
				if (player->IsAnimationDriven() ||
				    flags.all(RE::Actor::BOOL_FLAGS::kScenePackage) ||
				    flags.all(RE::Actor::BOOL_FLAGS::kInRandomScene)) {
					reasons.push_back("脚本/配对动画场景中（可能含实验室）");
				}
			}

			if (cfg.blockMovement) {
				if (state != nullptr &&
				    (state->IsSprinting() || state->IsSwimming() || state->IsFlying())) {
					reasons.push_back("奔跑/游泳/飞行中");
				}
				if (player->IsOnMount() || player->IsInMidair() ||
				    player->IsInRagdollState()) {
					reasons.push_back("骑乘/腾空/倒地中");
				}
			}

			if (cfg.blockMenus) {
				if (auto* ui = RE::UI::GetSingleton()) {
					static constexpr const char* kUnsafeMenus[] = {
						"DialogueMenu", "ContainerMenu", "BarterMenu", "GiftMenu",
						"CraftingMenu", "InventoryMenu", "JournalMenu", "MapMenu",
						"RaceSexMenu", "MainMenu", "LoadGameMenu", "SaveGameMenu"
					};
					for (const char* menu : kUnsafeMenus) {
						if (ui->IsMenuOpen(menu)) {
							reasons.push_back("菜单/对话打开中");
							break;
						}
					}
				}
			}

			if (cfg.blockNearbyEnemies) {
				if (auto* lists = RE::ProcessLists::GetSingleton()) {
					const auto   origin = player->GetPosition();
					const float  radius = static_cast<float>(std::max(0, cfg.enemyRadius));
					const float  radius2 = radius * radius;
					std::size_t  talking = 0;
					std::size_t  hostile = 0;

					for (auto& handle : lists->highActorHandles) {
						auto smart = handle.get();
						auto* actor = smart.get();
						if (actor == nullptr || actor == player) {
							continue;
						}

						if (auto* actorState = actor->AsActorState()) {
							if (actorState->actorState2.talkingToPlayer) {
								++talking;
							}
						}

						if (actor->IsDead() || !actor->IsHostileToActor(player)) {
							continue;
						}
						const auto pos = actor->GetPosition();
						const auto dx = pos.x - origin.x;
						const auto dy = pos.y - origin.y;
						const auto dz = pos.z - origin.z;
						if (dx * dx + dy * dy + dz * dz <= radius2) {
							++hostile;
						}
					}

					if (talking > 0) {
						reasons.push_back("NPC 交互中（多 NPC 场景不安全）");
					}
					if (hostile > 0) {
						reasons.push_back("附近有敌人");
					}
				}
			}

			return reasons;
		}

		std::string Join(const std::vector<std::string>& a_reasons)
		{
			std::string out;
			for (const auto& reason : a_reasons) {
				if (!out.empty()) {
					out += " · ";
				}
				out += reason;
			}
			return out;
		}

		void RecordBlock(const std::vector<std::string>& a_reasons)
		{
			const auto now = Clock::now();
			const auto text = Join(a_reasons);
			{
				std::lock_guard lock(s_statusLock);
				++s_status.savesBlocked;
				s_status.lastReason = text;
				s_lastReasons = a_reasons;
			}
			spdlog::warn("[SafeSave] save blocked: {}", text);

			bool notify = false;
			{
				std::lock_guard lock(s_statusLock);
				if (now - s_lastNotify >= std::chrono::seconds(3)) {
					s_lastNotify = now;
					notify = true;
				}
			}
			if (notify) {
				Notify::Push("当前不安全，未保存：" + text);
			}
		}

		void RecordSuccess(std::string_view a_name)
		{
			std::lock_guard lock(s_statusLock);
			++s_status.slotsCreated;
			s_status.lastSlot = SlotFromName(a_name);
			s_status.lastReason.clear();
			s_lastReasons.clear();
		}

		bool Thunk(RE::BGSSaveLoadManager* a_manager,
			std::int32_t                    a_deviceID,
			std::uint32_t                   a_outputStats,
			const char*                     a_fileName)
		{
			try {
				{
					std::lock_guard lock(s_statusLock);
					++s_status.savesSeen;
				}

				const auto original = OriginalSaveImpl();
				if (original == nullptr) {
					// The hook cannot be installed without a valid original
					// target, but fail closed instead of calling a null pointer.
					RecordBlock({ "安全保存未正确安装，已阻止本次保存" });
					return false;
				}
				if (!Ini::Get().safeSaveEnabled) {
					return original(a_manager, a_deviceID, a_outputStats, a_fileName);
				}

				auto reasons = UnsafeReasons();
				std::string target;
				if (reasons.empty()) {
					std::string why;
					if (!ResolveTargetName(a_fileName, target, why) && !why.empty()) {
						reasons.push_back(why);
					}
				}

				if (!reasons.empty()) {
					RecordBlock(reasons);
					// Report success so the engine shows no error dialog.
					return true;
				}

				const char* finalName = nullptr;
				{
					std::lock_guard lock(s_nameLock);
					s_namePool.push_back(std::move(target));
					finalName = s_namePool.back().c_str();
				}

				spdlog::info("[SafeSave] redirect save '{}' -> '{}'",
					a_fileName ? a_fileName : "(null)", finalName);

				const bool ok = original(a_manager, a_deviceID, a_outputStats, finalName);
				if (ok) {
					RecordSuccess(finalName);
				}
				return ok;
			} catch (const std::exception& e) {
				// Never let an exception cross the engine's call boundary.
				spdlog::error("[SafeSave] hook threw: {}", e.what());
				RecordBlock({ "安全保存内部错误，已阻止本次保存" });
				return true;
			} catch (...) {
				spdlog::error("[SafeSave] hook threw (unknown)");
				RecordBlock({ "安全保存内部错误，已阻止本次保存" });
				return true;
			}
		}
	}

	const Status& Last()
	{
		return s_status;
	}

	std::vector<std::string> LastBlockReasons()
	{
		std::lock_guard lock(s_statusLock);
		return s_lastReasons;
	}

	void OnLoaded()
	{
		std::lock_guard lock(s_statusLock);
		s_lastLoad = Clock::now();
	}

	void Initialize()
	{
		if (s_installed.exchange(true)) {
			return;
		}

		try {
			Guard::Initialize();
		} catch (...) {
			spdlog::warn("[SafeSave] save-directory discovery failed; falling back to unique names");
		}

		try {
			SKSE::AllocTrampoline(14);
			REL::Relocation<std::uintptr_t> callSite{ RE::Offset::BGSSaveLoadManager::Save };
			// CommonLibSSE-NG v3.x moved call patching onto the global
			// trampoline; REL::Relocation no longer has write_call().
			s_originalSaveImpl =
				SKSE::GetTrampoline().write_call<5>(callSite.address(), &Thunk);

			std::lock_guard lock(s_statusLock);
			s_status.installed = true;
			s_status.enabled = Ini::Get().safeSaveEnabled;
			s_status.note = "Save_Impl hook installed; no-overwrite + safe-time gate active";
			spdlog::info("[SafeSave] installed on Save_Impl (enabled={}, cooldown={}s)",
				s_status.enabled, Ini::Get().postLoadCooldown);
		} catch (const std::exception& e) {
			std::lock_guard lock(s_statusLock);
			s_status.installed = false;
			s_status.note = std::string{ "hook install failed: " } + e.what();
			spdlog::error("[SafeSave] hook install failed: {}", e.what());
		} catch (...) {
			std::lock_guard lock(s_statusLock);
			s_status.installed = false;
			s_status.note = "hook install failed (unknown)";
			spdlog::error("[SafeSave] hook install failed (unknown)");
		}
	}
}
