#include <Geode/Geode.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/PlayLayer.hpp>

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

static void changeSpeed(double delta) {
	auto mod = Mod::get();
	double minSpeed = mod->getSettingValue<double>("min-speed");
	double maxSpeed = mod->getSettingValue<double>("max-speed");

	double next = g_speed + delta;
	next = std::round(next * 100.0) / 100.0; // avoid float drift
	g_speed = std::clamp(next, minSpeed, maxSpeed);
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
		while (true) {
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

		CCScheduler::update(dt * static_cast<float>(g_speed));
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

		return true;
	}

	void postUpdate(float dt) {
		PlayLayer::postUpdate(dt);
		if (m_fields->label) {
			m_fields->label->setString(fmt::format("SPEED: x{:.2f}", g_speed).c_str());
		}
	}

	void onQuit() {
		if (Mod::get()->getSettingValue<bool>("reset-on-exit")) {
			g_speed = 1.0;
		}
		PlayLayer::onQuit();
	}
};
