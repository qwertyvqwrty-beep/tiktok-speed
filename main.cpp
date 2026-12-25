#include <Geode/Geode.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <random>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <thread>

#ifdef GEODE_IS_WINDOWS
#include <Windows.h>
#endif

using namespace geode::prelude;

// Current game speed multiplier. 1.0 = normal.
static double g_speed = 1.0;

// Key presses counted by the background thread, consumed every frame.
static std::atomic<int> g_pendingUp{0};
static std::atomic<int> g_pendingDown{0};
static std::atomic<int> g_pendingReset{0};
static std::atomic<int> g_pendingRestart{0};
static std::atomic<int> g_pendingTimeStop{0};
static std::atomic<int> g_pendingMistakeToggle{0};

// Time stop: the game is frozen for this many real seconds (change the 10 if you want).
static constexpr double kTimeStopSeconds = 10.0;
static std::chrono::steady_clock::time_point g_timeStopUntil{};

// Seconds of time stop left, 0 if it is not active.
static double timeStopRemaining() {
	auto now = std::chrono::steady_clock::now();
	if (now >= g_timeStopUntil) return 0.0;
	return std::chrono::duration<double>(g_timeStopUntil - now).count();
}

static void changeSpeed(double delta) {
	auto mod = Mod::get();
	double minSpeed = mod->getSettingValue<double>("min-speed");
	double maxSpeed = mod->getSettingValue<double>("max-speed");

	double next = g_speed + delta;
	next = std::round(next * 100.0) / 100.0; // avoid float drift
	g_speed = std::clamp(next, minSpeed, maxSpeed);
}

// ---- Mistakes for bots / macros (Numpad 9 turns them on/off) ----
// 1) EVERY attempt gets one planned mistake at a random level percent
//    (that jump and the next ones are skipped, so the cube really dies).
// 2) On top of that, every jump click can be skipped by chance, and the chance
//    grows with the game speed. From x3 it grows much faster.
//      chance per click = kMistakeBase * speed ^ kMistakeExponent
//      from x3 it is multiplied by kHighSpeedMultiplier * (1 + (speed - 3) * 0.5)
static constexpr float kMistakeMinPercent = 5.f;       // earliest percent of the planned mistake
static constexpr float kMistakeMaxPercent = 95.f;      // latest percent of the planned mistake
static constexpr int kFailClicks = 3;                  // jump clicks skipped when a mistake happens

static constexpr double kMistakeBase = 0.0005;         // random chance per click at x1.0
static constexpr double kMistakeExponent = 2.0;        // growth with speed
static constexpr double kHighSpeedMultiplier = 3.0;    // extra chance from x3 and up
static constexpr double kMistakeMaxChance = 0.5;       // upper limit per click

static bool g_mistakes = true;                  // on by default, Numpad 9 toggles it
static float g_mistakeAt = -1.f;                // percent of this attempt's planned mistake
static int g_failClicksLeft = 0;                // jump clicks still to skip after a mistake
static bool g_skipRelease[2] = {false, false};  // skip the release that belongs to a skipped click

static float randomRange(float a, float b) {
	static std::mt19937 rng{std::random_device{}()};
	std::uniform_real_distribution<float> dist(a, b);
	return dist(rng);
}

static double mistakeChance() {
	double chance = kMistakeBase * std::pow(g_speed, kMistakeExponent);
	if (g_speed >= 3.0) {
		chance *= kHighSpeedMultiplier * (1.0 + (g_speed - 3.0) * 0.5);
	}
	return std::min(chance, kMistakeMaxChance);
}

// Called at the start of every attempt and when mistakes are toggled.
static void planMistake() {
	g_skipRelease[0] = false;
	g_skipRelease[1] = false;
	g_failClicksLeft = 0;
	g_mistakeAt = -1.f;
	if (!g_mistakes) return;

	float current = 0.f;
	if (auto pl = PlayLayer::get()) current = pl->getCurrentPercent();

	float lo = std::max(kMistakeMinPercent, current + 1.f);
	float hi = std::max(lo + 1.f, kMistakeMaxPercent);
	g_mistakeAt = randomRange(lo, hi);
}

// Makes music and sound effects follow the game speed (pitch shifts with it).
static void applyAudioSpeed(bool stopped) {
	auto engine = FMODAudioEngine::sharedEngine();
	if (!engine || !engine->m_system) return;

	FMOD::ChannelGroup* master = nullptr;
	if (engine->m_system->getMasterChannelGroup(&master) == FMOD_OK && master) {
		// FMOD pitch only accepts a limited range
		float pitch = static_cast<float>(std::clamp(g_speed, 0.1, 10.0));
		master->setPitch(pitch);

		// Pause all sound while time is stopped, resume when it ends.
		static bool wasStopped = false;
		if (stopped != wasStopped) {
			master->setPaused(stopped);
			wasStopped = stopped;
		}
	}
}

#ifdef GEODE_IS_WINDOWS
// Checks one key. Counts a press on the down edge, and also when
// Windows reports that the key was pressed since the last check
// (low bit), so even a very short synthetic press is not lost.
static void pollKey(int vk, bool& wasDown, std::atomic<int>& counter) {
	SHORT state = GetAsyncKeyState(vk);
	bool isDown = (state & 0x8000) != 0;
	bool pressedSinceLastCheck = (state & 0x0001) != 0;
	if ((isDown && !wasDown) || pressedSinceLastCheck) {
		counter.fetch_add(1);
	}
	wasDown = isDown;
}

static void startKeyThread() {
	static bool started = false;
	if (started) return;
	started = true;

	std::thread([] {
		bool upDown = false;
		bool downDown = false;
		bool resetDown = false;
		bool restartDown = false;
		bool timeStopDown = false;
		bool mistakeToggleDown = false;
		while (true) {
			pollKey(VK_NUMPAD0, timeStopDown, g_pendingTimeStop); // Numpad 0 (NumLock on)
			pollKey(VK_NUMPAD9, mistakeToggleDown, g_pendingMistakeToggle); // Numpad 9 (NumLock on)
			pollKey(VK_DIVIDE, restartDown, g_pendingRestart); // Numpad /
			pollKey(VK_ADD, upDown, g_pendingUp);           // Numpad +
			pollKey(VK_SUBTRACT, downDown, g_pendingDown);  // Numpad -
			pollKey(VK_MULTIPLY, resetDown, g_pendingReset); // Numpad *
			std::this_thread::sleep_for(std::chrono::milliseconds(1));
		}
	}).detach();
}

$execute {
	startKeyThread();
}
#endif

// Runs every frame, also in menus and on the pause screen.
class $modify(SpeedScheduler, CCScheduler) {
	void update(float dt) {
		double step = Mod::get()->getSettingValue<double>("step");

		int up = g_pendingUp.exchange(0);
		int down = g_pendingDown.exchange(0);
		int reset = g_pendingReset.exchange(0);

		if (up > 0) changeSpeed(step * up);
		if (down > 0) changeSpeed(-step * down);
		if (reset > 0) g_speed = 1.0;

		// Numpad /  -> restart the current level (works without window focus)
		if (g_pendingRestart.exchange(0) > 0) {
			if (auto pl = PlayLayer::get()) {
				pl->resetLevel();
			}
		}

		// Numpad 0 -> freeze the game for kTimeStopSeconds (pressing again restarts the timer)
		if (g_pendingTimeStop.exchange(0) > 0) {
			g_timeStopUntil = std::chrono::steady_clock::now() +
				std::chrono::duration_cast<std::chrono::steady_clock::duration>(
					std::chrono::duration<double>(kTimeStopSeconds));
		}
		// Numpad 9 -> turn random mistakes on/off
		if (g_pendingMistakeToggle.exchange(0) > 0) {
			g_mistakes = !g_mistakes;
			planMistake();
		}

		bool stopped = timeStopRemaining() > 0.0;

		applyAudioSpeed(stopped);

		float scale = stopped ? 0.f : static_cast<float>(g_speed);
		CCScheduler::update(dt * scale);
	}
};

class $modify(SpeedPlayLayer, PlayLayer) {
	struct Fields {
		CCLabelBMFont* label = nullptr;
	};

	bool init(GJGameLevel* level, bool dontCreateObjects) {
		if (!PlayLayer::init(level, dontCreateObjects)) return false;

		auto winSize = CCDirector::get()->getWinSize();
		auto label = CCLabelBMFont::create("SPEED: x1.00", "bigFont.fnt");
		label->setScale(0.5f);
		label->setPosition({winSize.width / 2.f, winSize.height - 18.f});
		label->setOpacity(200);
		this->addChild(label, 1000);
		m_fields->label = label;
		planMistake();

		return true;
	}

	void postUpdate(float dt) {
		PlayLayer::postUpdate(dt);
		if (m_fields->label) {
			double left = timeStopRemaining();
			if (left > 0.0) {
				m_fields->label->setString(fmt::format("TIME STOP: {:.0f}s", std::ceil(left)).c_str());
			} else {
				m_fields->label->setString(fmt::format("SPEED: x{:.2f}", g_speed).c_str());
			}
		}
	}

	void resetLevel() {
		PlayLayer::resetLevel();
		planMistake();
	}

	void onQuit() {
		if (Mod::get()->getSettingValue<bool>("reset-on-exit")) {
			g_speed = 1.0;
		}
		PlayLayer::onQuit();
	}
};

// Skips jump clicks: once per attempt at the planned percent, and by chance depending on speed.
class $modify(MistakeBaseLayer, GJBaseGameLayer) {
	void handleButton(bool down, int button, bool isPlayer1) {
		if (g_mistakes && button == 1) {
			int idx = isPlayer1 ? 0 : 1;

			// The release that belongs to a skipped click is skipped too.
			if (!down && g_skipRelease[idx]) {
				g_skipRelease[idx] = false;
				return;
			}

			if (down) {
				bool miss = false;

				// Keep skipping until the planned mistake has really done its job.
				if (g_failClicksLeft > 0) {
					g_failClicksLeft--;
					miss = true;
				}

				// The planned mistake of this attempt.
				if (!miss && g_mistakeAt >= 0.f) {
					if (auto pl = PlayLayer::get()) {
						if (pl->getCurrentPercent() >= g_mistakeAt) {
							g_mistakeAt = -1.f;
							g_failClicksLeft = kFailClicks - 1;
							miss = true;
						}
					}
				}

				// Random mistake, more likely at high speed.
				if (!miss && randomRange(0.f, 1.f) < static_cast<float>(mistakeChance())) {
					miss = true;
				}

				if (miss) {
					g_skipRelease[idx] = true;
					return; // this click never happens
				}
			}
		}
		GJBaseGameLayer::handleButton(down, button, isPlayer1);
	}
};
