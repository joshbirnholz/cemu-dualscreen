#pragma once

#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "core/external_frame_link.hpp"
#include "layout/screen_id.hpp"

// Cemu's side of the handover to Dualscreen. Not vendored -- see README.md;
// everything under core/ and layout/ is a copy from that project and this is
// what Cemu wraps around it.
//
// One of these per process, because a Wii U has one television and one GamePad
// however many things want to talk about them. It lives here rather than in
// CemuCafe because CemuInput needs it too and CemuCafe already depends on
// CemuInput -- putting it the other way round would be a cycle.
//
// Everything is behind one lock, because m_producer is one object with no
// locking of its own and four different threads reach it: Poll() from the GPU
// thread, PublishScreen() from the background readback thread
// (m_dualscreenThread in VulkanRendererDualscreen.cpp), ReadInput() from
// wherever VPADRead ends up (game-controlled, and sometimes far faster than
// once a frame), and SendAudio() from Cemu's own audio thread every few
// milliseconds.
//
// A plain mutex, deliberately, and not a shared_mutex. It is tempting to say
// that PublishScreen(), SendAudio(), SendRumble() and ReadInput() touch
// disjoint state -- screen slots against audio against rumble -- and so could
// each hold a shared (reader) lock and run concurrently, excluding only Poll()
// tearing the connection down. That was tried, and it is wrong: all of them
// end up writing to the same control socket, and those writes are not atomic.
// write_best_effort() can commit part of a message and then wait for the
// socket to drain, so a second thread writing in that window puts its bytes in
// the middle of the first message and desynchronises the length-prefixed
// framing from then on. It surfaced as the GamePad's rumble silently never
// reaching the shell again.
//
// So everything stays behind this one lock, and the calls that must not wait
// for it -- SendAudio() and SendRumble(), both on threads that cannot stall --
// take it with try_to_lock. Missing it is then handled by keeping what they
// were carrying rather than discarding it: see m_pendingAudio for sound, and
// ExternalFrameProducer::send_rumble() for the motor's own state. Neither
// waits, and neither loses anything by not waiting.
class DualscreenCameraInput;

class DualscreenSession
{
public:
	static DualscreenSession& instance();
	~DualscreenSession();
	void SetCameraWanted(bool wanted);
	// Whether the game has the GamePad's microphone open, so a companion's is
	// only on while the game listens.
	void SetMicrophoneWanted(bool wanted);
	bool ReadCamera(std::vector<uint8_t>& nv12,uint32_t& width,uint32_t& height);

	// Where a shell is listening. Empty means this run is not handing its
	// screens anywhere, which is the normal case and costs nothing.
	static void SetSocketPath(std::string path);
	static bool IsEnabled();

	// A title started or stopped. Connecting is allowed to fail -- a Cemu
	// launched with a socket path that nothing is listening on plays the game
	// perfectly well on its own.
	void Start(int tvWidth, int tvHeight, int padWidth, int padHeight, double framesPerSecond);
	void Stop();
	bool IsRunning();
	// 32 kHz mono for MIC. Uses only the small capture-buffer lock, never
	// the video/control-socket lock. True also for connected-but-silent input.
	bool ReadMicrophone(int16_t* samples, size_t count);

	// Reads whatever the shell has sent and notices it going away. Cheap, and
	// safe to call more than once a frame. Also where the shell's most recent
	// screen request (see ShouldCapture) is picked up and, when it asks for
	// the television, where this end's own window is switched to the GamePad
	// -- the shell showing the television is the only reason this end would
	// ever need to show anything else.
	void Poll();

	// Whether this screen is the one the shell has actually asked to be sent
	// right now -- the one thing HandleDualscreenFrame and the audio path
	// need to know before doing any work at all. False for both screens is
	// the ordinary state of a run nothing has connected to yet, and for
	// whichever screen a connected shell is not currently watching: nothing
	// is captured, converted, or sent for it, the same as if no session
	// existed. See core/external_frame_link.hpp's RequestScreen.
	//
	// True too for a screen the shell asked to have mirrored -- sent as well
	// as shown here, for a web browser watching it through Web Play.
	bool ShouldCapture(ds::ScreenId screen);
	// Whether the shell asked for this screen to be sent instead of played
	// here: ShouldCapture() less the mirrored screens. A screen only mirrored
	// is still this machine's to show and hear.
	bool IsRequested(ds::ScreenId screen);
	// Whether a screen this machine is not sending anywhere should be heard
	// out of its own speakers. Only meaningful for a screen ShouldCapture()
	// said no to; see the definition.
	bool ShouldPlayLocally(ds::ScreenId screen);

	// The size a `sourceWidth` x `sourceHeight` screen is actually worth
	// handing over at: the shell's own display size, fitted to preserve the
	// picture's shape, or the source size unchanged when the shell has not
	// said (or is already smaller than what it asked for).
	//
	// This is what makes a graphics pack's resolution free rather than
	// ruinous. A 4K preset against a 1280x800 handheld is sixteen times the
	// pixels; sent whole, every one of them is copied out of video memory,
	// through shared memory, and then scaled back down on the shell's CPU --
	// measured at 14.6ms per frame of software scaling alone, on top of a
	// 33MB copy here. Reducing it on the GPU, where the frame already is and
	// where a blit does it for nothing, removes both.
	//
	// Lock-free for the same reason ShouldCapture() is, and called from the
	// same place: this runs on the GPU thread, per frame, alongside a Poll()
	// that holds m_mutex.
	void CaptureSize(int sourceWidth, int sourceHeight, int& outWidth, int& outHeight);

	// One screen, already XRGB8888 and tightly packed. Both screens of one
	// frame must go under the same serial or the two devices can show halves
	// of different moments. `capturedUs` is when the copy was recorded, by
	// ds::external_frame_clock_us(), so the shell can say how old frames are
	// by the time it has them; 0 means now.
	void PublishScreen(ds::ScreenId screen, uint64_t serial, const uint32_t* pixels, int width,
					   int height, uint64_t capturedUs = 0);

	// The game's own loading picture for a screen (meta/bootTvTex.tga for the
	// television, bootDrcTex.tga for the GamePad), which Cemu's window shows
	// while the shader cache loads. RGBA8 in memory order, top row first, like
	// PublishScreen()'s pixels. Kept from before a shell connects, since the
	// cache can start loading first, and sent by KeepLoadingImageShown() in
	// place of the screen until the game draws its first frame: a companion
	// joining while the game starts sees what this window does rather than
	// "Waiting for Cemu".
	void SetLoadingImage(ds::ScreenId screen, std::vector<uint32_t> pixels, int width, int height);
	// The game flipped a frame, of either screen: no loading picture is sent
	// from now on. Lock-free and cheap, for the GPU thread every frame.
	void NoteGameFrame() { m_gameDrewAtomic.store(true, std::memory_order_relaxed); }
	// While the game has drawn nothing yet: reads the link, as nothing else
	// does until the first frame, and sends the loading picture of each
	// screen the shell wants. For the GPU thread's loops before that frame --
	// the shader cache's progress, waiting for GX2Init, the idle command
	// loop. Returns at once otherwise, and does its work at most ten times a
	// second.
	void KeepLoadingImageShown();

	// Tagged by screen: a Wii U's TV and GamePad audio are independent, and
	// the shell routes each by whatever the player set that screen's own
	// audio target to. Never blocks: called from Cemu's own real-time audio
	// thread, where waiting on m_mutex would be heard as a stutter in
	// whichever screen's sound this machine is still playing locally, or a
	// gap in the buffer this same call is what feeds the shell. So it takes
	// m_mutex with try_to_lock and never waits -- but a block that misses the
	// lock is kept and sent with the next one rather than thrown away, since
	// throwing it away is itself a pop. See m_pendingAudio.
	void SendAudio(ds::ScreenId screen, const int16_t* interleavedStereo, size_t frames);

	// Tells the shell whether the GamePad's own motor is on right now, so it
	// can forward that to whatever the player is actually holding. Cheap to
	// call every time VPADController's own rumble state is read -- see
	// VPADController::update() -- since it is a no-op on the wire whenever
	// the value has not changed; see ExternalFrameProducer::send_rumble().
	// Sent whenever a shell is connected at all, not gated on ShouldCapture
	// the way video and audio are: the shell holds the GamePad's controls
	// regardless of which screen it is currently showing (ReadInput() above
	// is the same way), and a player's hands do not stop being the ones on
	// the GamePad just because their eyes are on the television right now.
	void SendRumble(bool active);

	// The pad the shell is sending, if it is sending one. False means Cemu's
	// own controllers are still in charge, which is how a run with no shell --
	// or one whose shell has not spoken yet -- behaves. Asking and reading are
	// one call so that a Poll() on another thread cannot land between them.
	bool ReadInput(ds::ExternalInput& out);

	// The same for one of the game's other players, 0 for Player 1 -- see
	// ds::kExternalPlayers. False when no shell is attached, or when the shell
	// says nothing is feeding that player: a controller that is not plugged in.
	bool ReadPlayerInput(int player, ds::ExternalInput& out);

	// That player's motor, on the same terms as SendRumble() above -- the
	// shell decides which pad, on which device, actually buzzes.
	void SendPlayerRumble(int player, bool active);

	// The size of the GamePad screen this session hands over, which is the
	// size the shell reports touches in.
	int PadWidth();
	int PadHeight();

	// Dualscreen's quick menu, drawn over this window's game while it is up
	// -- see ds::ExternalFrameProducer::take_overlay(). OverlayVisible() is
	// lock-free, for the render thread to ask every frame; TakeOverlay()
	// hands over the pixels (RGBA8, straight alpha) when they have changed
	// since it last did.
	bool OverlayVisible() const { return m_overlayVisibleAtomic.load(std::memory_order_relaxed); }
	// Whether it is the menu, which the keys, clicks and pads go to while it
	// is up, rather than a notice the game keeps them under.
	bool OverlayTakesInput() const { return m_overlayTakesInputAtomic.load(std::memory_order_relaxed); }
	bool TakeOverlay(std::vector<uint8_t>& rgba, int& width, int& height);
	// The menu coming up or going away, as the two pictures this window
	// animates it from itself -- see ds::ExternalOverlayAnimation. Once each,
	// like TakeOverlay().
	bool TakeOverlayAnimation(ds::ExternalOverlayAnimationFrames& out);
	// F1 in this window: Dualscreen opens or closes its menu, as it would for
	// F1 pressed in its own. Not Tab, which Cemu holds to show the GamePad.
	void SendMenuKey();

	// Where the overlay was last drawn in the main window, in the same pixels
	// its mouse events are given in -- set by the renderer each frame it
	// draws one. MapToOverlay() turns a point in the window into a fraction
	// of the overlay's width and height, and is false when none is drawn.
	void SetOverlayRect(float left, float top, float right, float bottom);
	bool MapToOverlay(float x, float y, float& outX, float& outY);
	// A click or touch on the overlay: where it went down and came up, as
	// MapToOverlay() gives them. Dualscreen treats it as a tap on its menu.
	void SendOverlayTap(float pressX, float pressY, float x, float y);
	// Everything the pointer does over the overlay -- down, each move, up,
	// the wheel -- as MapToOverlay() gives where. Dualscreen drags and turns
	// its menu's lists with it, and makes its own taps of it.
	void SendOverlayPointer(ds::ExternalOverlayPointerKind kind, float x, float y, float wheel = 0.0f);
	// A key of Dualscreen's menu going down or up in this window while the
	// menu is over it -- the arrows, Enter, Escape and the like, which this
	// window hears and Dualscreen's menu answers.
	void SendMenuKeyboard(ds::ExternalMenuKey key, bool down);

	// Dualscreen's quick menu pausing the game, as the HOME Menu would -- see
	// coreinit_Misc.cpp. TakePauseRequest() hands over what Dualscreen asked
	// for (true: pause, false: go on) since the last call, oldest first, for
	// the GPU thread to pass to coreinit right after Poll(). This lives in
	// CemuInput's half and coreinit in CemuCafe's, so the session cannot
	// call it itself.
	bool TakePauseRequest(bool& outPause);
	// Where the game is, as coreinit says. Told to Dualscreen, and kept for
	// GamePaused(), which is lock-free for the render and audio threads.
	void ReportPauseState(ds::ExternalPauseState state);
	bool GamePaused() const { return m_gamePausedAtomic.load(std::memory_order_relaxed); }
	// Once per pause: whether both screens are still owed to Dualscreen as
	// they were when the game stopped -- it blurs whichever this window shows
	// behind its menu, and the other once the player swaps them. Sent whether
	// or not Dualscreen asked for them, since it does not otherwise get the
	// one this window shows.
	bool TakeStillWanted() { return m_stillWantedAtomic.exchange(false, std::memory_order_relaxed); }

	// Dualscreen's Pointer setting, for this window: 1 shown, 0 hidden, -1
	// when no Dualscreen is attached to say. Only the pointer: a click still
	// touches the GamePad's screen either way, since on a touchscreen that is
	// how a finger arrives. Lock-free, for the UI thread's cursor timer.
	int PointerSetting() const
	{
		if (!m_runningAtomic.load(std::memory_order_relaxed))
			return -1;
		return m_pointerShownAtomic.load(std::memory_order_relaxed) ? 1 : 0;
	}

	// What Dualscreen's menu asks of Cemu itself: the game's graphics packs,
	// Cemu's own options, an amiibo scanned. All of it is the UI thread's
	// business, as it is when Cemu's own windows do it, so the session only
	// collects the asks and calls `handler` -- from the GPU thread, inside
	// Poll(), so it must only hand the work over (CallAfter) -- and the UI
	// thread takes them and answers. Set before the session starts, which
	// offers Dualscreen only what something is there to answer.
	void SetRequestHandler(std::function<void()> handler);
	bool TakeGraphicPacksWanted();
	bool TakeGraphicPackChange(ds::ExternalGraphicPackChange& out);
	void SendGraphicPacks(const std::vector<ds::ExternalGraphicPack>& packs);
	bool TakeOptionsWanted();
	bool TakeOptionChange(std::string& id, int& choice);
	void SendOptions(const std::vector<ds::ExternalOption>& options);
	bool TakeAmiiboScan(std::string& path,bool& physical);
    void RegisterPhysicalAmiibo(const std::string& path,const std::vector<uint8_t>& bytes);
    std::optional<bool> WritePhysicalAmiibo(const std::string& path,const std::vector<uint8_t>& bytes);
	void SendAmiiboResult(ds::ExternalAmiiboResult result);
	// What the game is looking for now, said to Dualscreen when it changes --
	// see kExternalFeatureAmiiboReading. Called every frame from the GPU
	// thread, which can reach nn_nfp and nfc, as the session cannot.
	void SetAmiiboReading(ds::ExternalAmiiboReading reading);
	// Which players something is feeding, when that has changed since last
	// asked: a pad unplugged, or unassigned in Dualscreen's Controller Order,
	// stops feeding its player. `attached` is false once no shell is, when
	// nothing is to be read into `fed`. Asked for on the UI thread, like the
	// rest, which unplugs and plugs the game's controllers to match.
	bool TakePlayersFed(std::array<bool, ds::kExternalPlayers>& fed, bool& attached);
	// The real Wii Remotes Cemu reads itself -- see
	// ds::kExternalFeatureRealWiimotes: every one connected, told to
	// Dualscreen when anything about one changes, and which one Dualscreen has
	// each player as, by id (0 for none, and for all with no shell attached).
	// The UI thread's, like the rest of Dualscreen's requests.
	void SendRealWiimotes(const std::vector<ds::ExternalRealWiimote>& wiimotes);
	std::array<uint32_t, ds::kExternalPlayers> RealWiimotePlayers();

	// The game's own dialogs -- its keyboard (swkbd.cpp), its error messages
	// (erreula.cpp) -- shown by Dualscreen in place of Cemu's while it wants
	// them, typed into and answered there. All three are the render
	// thread's, which draws them otherwise; TakesGameDialogs() is lock-free.
	bool TakesGameDialogs() const { return m_gameDialogsWantedAtomic.load(std::memory_order_relaxed); }
	void ShowGameDialog(const ds::ExternalGameDialog& dialog);
	// The answer to the dialog numbered `serial`, once Dualscreen gives one.
	// Each kind numbers its own dialogs apart from the others'.
	bool TakeGameDialogAnswer(uint32_t serial, ds::ExternalGameDialogAnswer& out);

private:
	// Every method that reaches m_producer takes this, exclusively -- see the
	// class comment for why a shared_mutex is not safe here.
	std::mutex m_cameraMutex;
	std::unique_ptr<DualscreenCameraInput> m_camera;
	std::atomic<bool> m_cameraWanted{false};
	std::atomic<bool> m_microphoneWanted{false};
	bool m_cameraImageLogged=false;
	uint32_t m_cameraRestart=0;
	std::mutex m_microphoneMutex;
	std::deque<int16_t> m_microphone;
	bool m_microphoneConnected = false;
	std::mutex m_mutex;
	ds::ExternalFrameProducer m_producer;
	// See SetLoadingImage(). The pictures are under m_mutex; the atomics are
	// what KeepLoadingImageShown() checks first, without it.
	struct LoadingImage
	{
		std::vector<uint32_t> pixels;
		int width = 0;
		int height = 0;
		bool logged = false;
		std::chrono::steady_clock::time_point sentAt{};
	};
	LoadingImage m_loading[2];
	std::atomic<bool> m_haveLoadingAtomic{false};
	std::atomic<bool> m_gameDrewAtomic{false};
	std::atomic<int64_t> m_loadingNextCheckNs{0};
	bool m_running = false;
	int m_padWidth = 0;
	int m_padHeight = 0;
	// The screen the shell most recently asked for, updated from Poll().
	// Absent means either nothing has connected yet or a connected shell
	// explicitly asked for nothing -- both look the same from here: capture
	// and send neither screen.
	std::optional<ds::ScreenId> m_requestedScreen;
	// Lock-free mirrors of m_running/m_requestedScreen, written alongside them
	// (under m_mutex, so still only ever from one thread at a time) and read
	// by ShouldCapture() without the lock at all -- see that function's own
	// comment for why. -1/0/1 rather than an atomic<optional<ScreenId>>,
	// which is not itself lock-free on every platform this builds for.
	std::atomic<bool> m_runningAtomic{false};
	std::atomic<int> m_requestedScreenAtomic{-1};
	// The screens to send as well as show, bit 0 the TV and bit 1 the
	// GamePad -- see ds::kExternalFeatureMirror. Same terms again.
	std::atomic<int> m_mirroredAtomic{0};
	// And the size cap alongside it, written and read on exactly the same
	// terms. Zero means the shell expressed no preference, which is what a
	// shell that has not yet learned its own companion's display size sends
	// -- and what every shell built before this existed sends always.
	std::atomic<int> m_requestedMaxWidthAtomic{0};
	std::atomic<int> m_requestedMaxHeightAtomic{0};
	// And which screen the shell says this machine's own window is showing,
	// on the same terms again. -1 means the shell has no opinion, which is
	// what one built before this existed always sends -- and which
	// ShouldPlayLocally() reads as "carry on as before".
	std::atomic<int> m_shownScreenAtomic{-1};
	// Sound that arrived while m_mutex was busy, per screen, waiting to go out
	// with the next block that gets through.
	//
	// SendAudio() cannot wait for the lock -- it runs on the real-time audio
	// thread -- but the block it is holding must not simply be dropped for
	// that either: dropping it takes about 12ms of sound out of the middle of
	// a waveform, and a step discontinuity like that is exactly what a pop is.
	// PublishScreen() holds m_mutex for around a millisecond per frame, which
	// against 87 audio blocks a second is a collision roughly once a second --
	// once a second is not "rare", it is audible. Kept here instead and sent
	// with the next block, which costs that sound a few milliseconds of extra
	// delay and loses none of it.
	//
	// Guarded by its own small mutex rather than by m_mutex, which would
	// defeat the point: it is only ever held for a copy between two buffers,
	// never across a socket write, so nothing that takes it can be made to
	// wait on the link.
	std::mutex m_pendingAudioMutex;
	std::vector<int16_t> m_pendingAudio[2];

	// Said once rather than every frame: a session that cannot connect is a
	// normal way to run, and a session that keeps failing is one line of
	// explanation, not a log.
	bool m_reportedFailure = false;
	// Indexed by screen (Top: 0, Bottom: 1), not one shared flag -- a publish
	// failure on one screen (the television, say, first to try a too-large
	// frame right after a graphics pack loads) must not silence the other
	// screen's own first failure later on (off-TV play switching the GamePad
	// to mirror that same too-large picture, minutes into a session): that
	// second failure is a different fact, on a different screen, and a shared
	// flag made it invisible -- exactly what turned a one-line "cannot be
	// carried: 3840x2160" into a mysteriously silent stuck picture the one
	// time this mattered in practice.
	bool m_reportedPublishFailure[2] = {false, false};
	bool m_reportedAudioFailure = false;

	// The overlay as Poll() last took it, waiting for the renderer.
	std::atomic<bool> m_overlayVisibleAtomic{false};
	std::atomic<bool> m_overlayTakesInputAtomic{false};
	// Pause requests Poll() took from the link, waiting for TakePauseRequest().
	std::vector<bool> m_pauseRequests;
	std::atomic<bool> m_gamePausedAtomic{false};
	std::atomic<bool> m_stillWantedAtomic{false};
	std::atomic<bool> m_pointerShownAtomic{true};
	std::atomic<bool> m_gameDialogsWantedAtomic{false};
	// What Dualscreen asked of Cemu itself, for the UI thread.
	std::mutex m_requestsMutex;
	std::function<void()> m_requestHandler;
	bool m_graphicPacksWanted = false;
	std::vector<ds::ExternalGraphicPackChange> m_graphicPackChanges;
	bool m_optionsWanted = false;
	std::vector<std::pair<std::string, int>> m_optionChanges;
	std::vector<std::pair<std::string,bool>> m_amiiboScans;
    std::string m_physicalAmiiboPath;
    std::vector<uint8_t> m_physicalAmiiboBytes;
    uint32_t m_amiiboWriteSerial=0;
	// Under m_requestsMutex: which players were fed when last looked, and
	// whether that has changed since TakePlayersFed() was last asked.
	std::array<bool, ds::kExternalPlayers> m_playersFed{};
	bool m_playersAttached = false;
	bool m_playersFedChanged = false;
	// Under m_requestsMutex.
	std::vector<ds::ExternalGameDialogAnswer> m_gameDialogAnswers;
	std::mutex m_overlayRectMutex;
	float m_overlayRect[4] = {0, 0, 0, 0};
	std::mutex m_overlayMutex;
	std::vector<uint8_t> m_overlayPixels;
	int m_overlayWidth = 0;
	int m_overlayHeight = 0;
	bool m_overlayFresh = false;
	ds::ExternalOverlayAnimationFrames m_overlayAnimation;
	bool m_overlayAnimationFresh = false;
};
