#include <Geode/Geode.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/PlayLayer.hpp>

#include <algorithm>
#include <cmath>

#ifdef GEODE_IS_WINDOWS
#include <Windows.h>
#endif

using namespace geode::prelude;

// Current game speed multiplier. 1.0 = normal.
static double g_speed = 1.0;

static void changeSpeed(double delta) {
	auto mod = Mod::get();
	double minSpeed = mod->getSettingValue<double>("min-speed");
	double maxSpeed = mod->getSettingValue<double>("max-speed");

	double next = g_speed + delta;
	next = std::round(next * 100.0) / 100.0; // avoid float drift (0.05 * N)
	g_speed = std::clamp(next, minSpeed, maxSpeed);
}

#ifdef GEODE_IS_WINDOWS
// True only on the frame a key goes from released to pressed.
// GetAsyncKeyState works even when the GD window is not focused,
// so TikFinity can press the keys while you work in other windows.
static bool keyPressedOnce(int vk, bool& wasDown) {
	bool isDown = (GetAsyncKeyState(vk) & 0x8000) != 0;
	bool pressed = isDown && !wasDown;
	wasDown = isDown;
	return pressed;
}
#endif

// Runs every frame, also in menus and on the pause screen.
// Scaling dt here is the same trick speedhack mods use.
class $modify(SpeedScheduler, CCScheduler) {
	void update(float dt) {
#ifdef GEODE_IS_WINDOWS
		static bool upDown = false;
		static bool downDown = false;
		static bool resetDown = false;

		double step = Mod::get()->getSettingValue<double>("step");

		// Numpad +  -> faster
		if (keyPressedOnce(VK_ADD, upDown)) changeSpeed(step);
		// Numpad -  -> slower
		if (keyPressedOnce(VK_SUBTRACT, downDown)) changeSpeed(-step);
		// Numpad *  -> back to 1.0
		if (keyPressedOnce(VK_MULTIPLY, resetDown)) g_speed = 1.0;
#endif
		CCScheduler::update(dt * static_cast<float>(g_speed));
	}
};

class $modify(SpeedPlayLayer, PlayLayer) {
	struct Fields {
		CCLabelBMFont* label = nullptr;
	};

	bool init(GJGameLevel* level, bool useReplay, bool dontCreateObjects) {
		if (!PlayLayer::init(level, useReplay, dontCreateObjects)) return false;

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
