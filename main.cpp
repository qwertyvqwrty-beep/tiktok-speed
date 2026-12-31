#include <Geode/Geode.hpp>
#include <Geode/modify/CCScheduler.hpp>
#include <Geode/modify/PlayLayer.hpp>
#include <Geode/modify/GJBaseGameLayer.hpp>
#include <random>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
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
static std::atomic<int> g_pendingFineUp{0};
static std::atomic<int> g_pendingFineDown{0};
static std::atomic<int> g_pendingFineRandom{0};

// Small speed change for chat comments (Numpad 8 = +, Numpad 2 = -, Numpad 5 = random + or -).
static constexpr double kFineStep = 0.01;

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
//    (that jump and all the next ones are skipped, so the cube really dies).
// 2) On top of that, every jump click can be skipped by chance. The chance goes up
//    a little every time the speed rises by kMistakeStepSize, starting from x1:
//      chance per click = kMistakeBase * kMistakeStepGrowth ^ (steps above x1.0)
// 3) Only below kWrongJumpsMaxSpeed some of the random mistakes are "wrong jumps"
//    (a burst of extra clicks) instead of a skipped click.
static constexpr float kMistakeMinPercent = 5.f;       // earliest percent of the planned mistake
static constexpr float kMistakeMaxPercent = 95.f;      // latest percent of the planned mistake

static constexpr double kMistakeBase = 0.003;          // random chance per click at x1.0
static constexpr double kMistakeStepSize = 0.05;       // every time the speed goes up by this much...
static constexpr double kMistakeStepGrowth = 1.0663;   // ...the chance gets this many times bigger (1.0663^10 is about 1.9)
static constexpr double kMistakeMaxChance = 0.5;       // upper limit per click

// The closer to the end of the level, the more likely a mistake: the chance is multiplied by
//   1 + kProgressBoost * (percent / 100) ^ kProgressPower
static constexpr double kProgressBoost = 60.0;
static constexpr double kProgressPower = 3.0;

// The "wall": every attempt the cube is killed at a random percent between these two,
// so the level can never be finished while mistakes are on.
static constexpr float kWallMinPercent = 94.5f;
static constexpr float kWallMaxPercent = 95.5f;
static float g_wallAt = 1000.f;                 // percent of this attempt's wall (1000 = no wall)

static bool g_mistakes = true;                  // on by default, Numpad 9 toggles it
static float g_mistakeAt = -1.f;                // percent of this attempt's planned mistake
static bool g_failing = false;                  // after the planned mistake: skip EVERY jump until the attempt ends
static bool g_skipRelease[2] = {false, false};  // skip the release that belongs to a skipped click

// Second kind of mistake: "wrong jumps" (random extra clicks at wrong moments).
static constexpr float kWrongJumpsShare = 0.5f;     // share of random mistakes that are wrong jumps (only below the speed below)
static constexpr double kWrongJumpsMaxSpeed = 2.0;  // wrong jumps only happen below this speed
static constexpr float kWrongJumpChance = 0.12f;    // chance per frame of an extra jump while it is active
static constexpr int kWrongJumpBurstFrames = 40;    // length of a wrong-jumps burst for random mistakes (frames)
static int g_wrongJumpFrames = 0;                   // frames of wrong jumps still to do (a short burst)
static bool g_wrongJumpHeld = false;                // an extra jump is currently held down
static bool g_injecting = false;                    // true while the mod itself sends a click

static float randomRange(float a, float b) {
	static std::mt19937 rng{std::random_device{}()};
	std::uniform_real_distribution<float> dist(a, b);
	return dist(rng);
}

static float currentPercent() {
	auto pl = PlayLayer::get();
	return pl ? pl->getCurrentPercent() : 0.f;
}

static double mistakeChance(float percent) {
	// Whole steps of kMistakeStepSize the speed is above x1.0 (negative below x1.0).
	double steps = std::floor((g_speed - 1.0) / kMistakeStepSize + 1e-9);
	double chance = kMistakeBase * std::pow(kMistakeStepGrowth, steps);

	// Mistakes get more likely towards the end of the level.
	double progress = std::clamp(static_cast<double>(percent) / 100.0, 0.0, 1.0);
	chance *= 1.0 + kProgressBoost * std::pow(progress, kProgressPower);

	return std::min(chance, kMistakeMaxChance);
}

// Called at the start of every attempt and when mistakes are toggled.
static void planMistake() {
	g_skipRelease[0] = false;
	g_skipRelease[1] = false;
	g_failing = false;
	g_wrongJumpFrames = 0;
	g_wrongJumpHeld = false;
	g_mistakeAt = -1.f;
	g_wallAt = g_mistakes ? randomRange(kWallMinPercent, kWallMaxPercent) : 1000.f;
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
		bool fineUpDown = false;
		bool fineDownDown = false;
		bool fineRandomDown = false;
		while (true) {
			pollKey(VK_NUMPAD0, timeStopDown, g_pendingTimeStop); // Numpad 0 (NumLock on)
			pollKey(VK_NUMPAD9, mistakeToggleDown, g_pendingMistakeToggle); // Numpad 9 (NumLock on)
			pollKey(VK_NUMPAD8, fineUpDown, g_pendingFineUp);               // Numpad 8 (NumLock on)
			pollKey(VK_NUMPAD2, fineDownDown, g_pendingFineDown);           // Numpad 2 (NumLock on)
			pollKey(VK_NUMPAD5, fineRandomDown, g_pendingFineRandom);       // Numpad 5 (NumLock on)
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
		// Numpad 8 / 2 / 5 -> small speed change (+0.01 / -0.01 / random one of them)
		int fineUp = g_pendingFineUp.exchange(0);
		int fineDown = g_pendingFineDown.exchange(0);
		int fineRandom = g_pendingFineRandom.exchange(0);
		if (fineUp > 0) changeSpeed(kFineStep * fineUp);
		if (fineDown > 0) changeSpeed(-kFineStep * fineDown);
		for (int i = 0; i < fineRandom; i++) {
			changeSpeed(randomRange(0.f, 1.f) < 0.5f ? kFineStep : -kFineStep);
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

// ---- Speed label look: color and difficulty face ----
static ccColor3B mixColor(ccColor3B a, ccColor3B b, float t) {
	t = std::clamp(t, 0.f, 1.f);
	return ccColor3B{
		static_cast<GLubyte>(a.r + (b.r - a.r) * t),
		static_cast<GLubyte>(a.g + (b.g - a.g) * t),
		static_cast<GLubyte>(a.b + (b.b - a.b) * t)
	};
}

// White -> red -> purple -> almost black as the speed grows.
static ccColor3B speedColor() {
	float sp = static_cast<float>(g_speed);
	if (sp <= 1.f) return ccColor3B{255, 255, 255};
	if (sp <= 3.f) return mixColor({255, 255, 255}, {255, 40, 40}, (sp - 1.f) / 2.f);
	if (sp <= 6.f) return mixColor({255, 40, 40}, {170, 40, 230}, (sp - 3.f) / 3.f);
	return mixColor({170, 40, 230}, {35, 0, 50}, (sp - 6.f) / 6.f);
}

// Which of Geometry Dash's own difficulty faces to show for the current speed.
// Numbers are the game's face ids: 1 easy, 2 normal, 3 hard, 4 harder, 5 insane,
// 7 easy demon, 8 medium demon, 6 hard demon, 9 insane demon, 10 extreme demon.
// (The demon ids are from memory - if a face looks wrong, change the number here.)
static int speedFace() {
	double sp = g_speed;
	if (sp < 0.8) return 1;
	if (sp < 1.3) return 2;
	if (sp < 2.0) return 3;
	if (sp < 3.0) return 4;
	if (sp < 5.0) return 5;
	if (sp < 7.0) return 7;
	if (sp < 10.0) return 8;
	if (sp < 15.0) return 6;
	if (sp < 22.0) return 9;
	return 10;
}

// ---- Vignette: dark/colored edges of the screen, same color as the speed text ----
static ccColor3B vignetteColor() {
	return timeStopRemaining() > 0.0 ? ccColor3B{120, 220, 255} : speedColor();
}

static GLubyte vignetteAlpha() {
	if (timeStopRemaining() > 0.0) return 110;
	double t = std::clamp((g_speed - 1.0) / 9.0, 0.0, 1.0); // full strength at x10
	return static_cast<GLubyte>(t * 190.0);
}

class $modify(SpeedPlayLayer, PlayLayer) {
	struct Fields {
		CCLabelBMFont* label = nullptr;
		GJDifficultySprite* face = nullptr;
		int faceId = -999;
		CCLayerGradient* vignette[4] = {nullptr, nullptr, nullptr, nullptr};
		double lastSpeed = 1.0; // speed shown last time, to notice changes
	};

	// Four gradient strips along the screen edges: top, bottom, left, right.
	void createVignette() {
		auto win = CCDirector::get()->getWinSize();
		float edgeV = win.height * 0.28f;
		float edgeH = win.width * 0.2f;
		ccColor4B none{0, 0, 0, 0};

		CCPoint dirs[4] = {CCPoint{0.f, -1.f}, CCPoint{0.f, 1.f}, CCPoint{1.f, 0.f}, CCPoint{-1.f, 0.f}};
		CCSize sizes[4] = {
			CCSize{win.width, edgeV}, CCSize{win.width, edgeV},
			CCSize{edgeH, win.height}, CCSize{edgeH, win.height}
		};
		CCPoint pos[4] = {
			CCPoint{0.f, win.height - edgeV}, CCPoint{0.f, 0.f},
			CCPoint{0.f, 0.f}, CCPoint{win.width - edgeH, 0.f}
		};

		for (int i = 0; i < 4; i++) {
			auto g = CCLayerGradient::create(none, none, dirs[i]);
			g->setContentSize(sizes[i]);
			g->setPosition(pos[i]);
			this->addChild(g, 900);
			m_fields->vignette[i] = g;
		}
	}

	void updateVignette() {
		auto color = vignetteColor();
		GLubyte alpha = vignetteAlpha();
		for (auto g : m_fields->vignette) {
			if (!g) continue;
			g->setStartColor(color);
			g->setEndColor(color);
			g->setStartOpacity(alpha);
			g->setEndOpacity(0);
			g->setVisible(alpha > 0);
		}
	}

	// Creates the difficulty face again whenever the face for the current speed changes.
	void refreshFace() {
		int id = speedFace();
		if (m_fields->face && id == m_fields->faceId) return;

		if (m_fields->face) {
			m_fields->face->removeFromParent();
			m_fields->face = nullptr;
		}
		auto face = GJDifficultySprite::create(id, GJDifficultyName::Short);
		if (!face) return;
		face->setScale(0.55f);
		this->addChild(face, 1000);
		m_fields->face = face;
		m_fields->faceId = id;
	}

	bool init(GJGameLevel* level, bool dontCreateObjects) {
		if (!PlayLayer::init(level, dontCreateObjects)) return false;

		auto winSize = CCDirector::get()->getWinSize();
		auto label = CCLabelBMFont::create("SPEED: x1.00", "bigFont.fnt");
		label->setScale(0.5f);
		label->setPosition({winSize.width / 2.f, winSize.height - 18.f});
		label->setOpacity(235);
		this->addChild(label, 1000);
		m_fields->label = label;
		createVignette();
		planMistake();

		return true;
	}

	void postUpdate(float dt) {
		PlayLayer::postUpdate(dt);

		// A new attempt started (death, restart, checkpoint): plan its mistake and wall again.
		// This is done here too, not only in resetLevel, because some bots restart the level
		// in other ways and then the wall and the planned mistake would stay used up.
		float percent = this->getCurrentPercent();
		static float s_lastPercent = 0.f;
		if (percent < s_lastPercent - 1.f) planMistake();
		s_lastPercent = percent;

		// The wall: the cube dies right before the end of the level.
		if (g_mistakes && m_player1 && !m_player1->m_isDead && percent >= g_wallAt) {
			g_wallAt = 1000.f; // only once per attempt
			this->destroyPlayer(m_player1, m_anticheatSpike);
			// If something blocked the death, force a restart instead.
			if (!m_player1->m_isDead) {
				this->resetLevel();
			}
		}

		// Wrong jumps: random extra clicks at wrong moments.
		if (g_wrongJumpHeld || g_wrongJumpFrames > 0) {
			bool canClick = m_player1 && !m_player1->m_isDead && timeStopRemaining() <= 0.0;
			g_injecting = true;
			if (g_wrongJumpHeld) {
				this->handleButton(false, 1, true);   // let go of the extra jump
				g_wrongJumpHeld = false;
			} else if (canClick && randomRange(0.f, 1.f) < kWrongJumpChance) {
				this->handleButton(true, 1, true);    // extra jump
				g_wrongJumpHeld = true;
			}
			g_injecting = false;
			if (g_wrongJumpFrames > 0 && g_wrongJumpFrames != INT_MAX) g_wrongJumpFrames--;
		}

		updateVignette();

		if (m_fields->label) {
			double left = timeStopRemaining();
			if (left > 0.0) {
				m_fields->label->setString(fmt::format("TIME STOP: {:.0f}s", std::ceil(left)).c_str());
				m_fields->label->setColor(ccColor3B{120, 220, 255});
			} else {
				m_fields->label->setString(fmt::format("SPEED: x{:.2f}", g_speed).c_str());
				m_fields->label->setColor(speedColor());

				// A small "pop" when the speed changes: bigger when faster, smaller when slower.
				if (std::abs(g_speed - m_fields->lastSpeed) > 1e-6) {
					float peak = g_speed > m_fields->lastSpeed ? 0.68f : 0.38f;
					m_fields->lastSpeed = g_speed;
					m_fields->label->stopAllActions();
					m_fields->label->setScale(0.5f);
					m_fields->label->runAction(CCSequence::create(
						CCScaleTo::create(0.07f, peak),
						CCScaleTo::create(0.14f, 0.5f),
						nullptr
					));
				}
			}

			refreshFace();
			if (m_fields->face) {
				auto label = m_fields->label;
				float x = label->getPositionX() - label->getScaledContentSize().width / 2.f - 16.f;
				m_fields->face->setPosition({x, label->getPositionY()});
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
		// Clicks sent by the mod itself (wrong jumps) always go through.
		if (g_injecting) {
			GJBaseGameLayer::handleButton(down, button, isPlayer1);
			return;
		}

		if (g_mistakes && button == 1) {
			int idx = isPlayer1 ? 0 : 1;

			// The release that belongs to a skipped click is skipped too.
			if (!down && g_skipRelease[idx]) {
				g_skipRelease[idx] = false;
				return;
			}

			if (down) {
				bool miss = false;

				// After the planned mistake no more jumps happen until the attempt ends,
				// so the cube always dies.
				if (g_failing) {
					miss = true;
				}

				// The planned mistake of this attempt.
				if (!miss && g_mistakeAt >= 0.f) {
					if (auto pl = PlayLayer::get()) {
						if (pl->getCurrentPercent() >= g_mistakeAt) {
							g_mistakeAt = -1.f;
							g_failing = true;
							miss = true;
						}
					}
				}

				// Random mistake, more likely at high speed.
				if (!miss && randomRange(0.f, 1.f) < static_cast<float>(mistakeChance(currentPercent()))) {
					if (g_speed < kWrongJumpsMaxSpeed && randomRange(0.f, 1.f) < kWrongJumpsShare) {
						// A burst of wrong jumps; this click still happens.
						g_wrongJumpFrames = std::max(g_wrongJumpFrames, kWrongJumpBurstFrames);
					} else {
						miss = true; // this click is skipped
					}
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
