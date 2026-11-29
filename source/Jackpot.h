#pragma once

#include "Controls.h"
#include "Craps.h"
#include "FileBytes.h"
#include "Lottery.h"
#include "MoneyWheel.h"
#include "Roulette.h"
#include "Shower.h"
#include "Slots.h"
#include "SymbolArt.h"
#include "Transport.h"
#include "Typeface.h"

#include <FFGLSDK.h>

// After FFGLSDK.h, which is where FFUInt32 comes from.
#include "StoatworksAboutParams.h"

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace jackpot
{
/// Seconds a win's banner (and the celebration) stays up; a money wheel keeps
/// a landed result this long before a new face is painted on.
constexpr double kBannerFor = 3.5;

/// Everything one play is: the game it was, its plan, and when it began.
struct Play
{
	Game game = Game::Slots;
	slots::Plan slots;
	roulette::Plan roulette;
	wheel::Plan wheel;
	craps::Plan craps;
	lottery::Plan lottery;

	const Playback& Clock() const;
	const Outcome& Result() const;
	bool Idle() const;
};

/**
    The planner's one worker thread: started by the first play that is planned
    off the render thread (never by a constructor), it lives as long as the
    plugin and is joined by its destructor.

    Up to 0.2.0 every Play of the roulette, money wheel, craps and lottery
    started a thread of its own (std::async), and a press while a spin was
    still being planned left the old one running to its next cancellation poll
    beside the new one: a thread per press, and thread creation -- which can
    throw into the host's render call -- on every one. Now there is one, and
    one job slot: a new job takes the place of one still queued and cancels the
    one being planned, whose play is then dropped. The render thread never
    waits on it; it takes a finished play when there is one.
*/
class PlanWorker
{
public:
	/// A plan: the request is captured by value, and the job polls `cancel`.
	using Job = std::function< Play( const std::atomic< bool >* cancel ) >;

	PlanWorker() = default;
	~PlanWorker();
	PlanWorker( const PlanWorker& )            = delete;
	PlanWorker& operator=( const PlanWorker& ) = delete;

	/// Plan `job` on the worker, starting it if this is the first. Returns the
	/// job's ticket, or 0 if there is no worker (the thread would not start):
	/// plan on the caller's thread instead.
	uint64_t Submit( Job job );
	/// Drop whatever is queued or being planned.
	void Cancel();
	/// The play for `ticket`, if it has finished. Never waits for one.
	bool Take( uint64_t ticket, Play& out );
	/// Cancel, stop and join. Safe to call more than once.
	void Stop();

private:
	void Run();

	std::mutex mutex;
	std::condition_variable wake;
	std::thread thread;
	std::atomic< bool > cancel { false };///< the job being planned: give up
	bool stopping = false;
	bool queued   = false;
	Job job;
	uint64_t queuedTicket = 0, nextTicket = 0;
	bool done             = false;
	uint64_t doneTicket   = 0;
	Play result;
};

/**
    The plugin: the source (a casino game on its own, or on nothing) and, with
    `isEffect`, the Over effect (the same, over the clip, which can also be a
    reel symbol). One class, two registrations.
*/
class JackpotPlugin : public CFFGLPlugin
{
public:
	explicit JackpotPlugin( bool isEffect );
	~JackpotPlugin() override;

	FFResult InitGL( const FFGLViewportStruct* viewport ) override;
	FFResult ProcessOpenGL( ProcessOpenGLStruct* input ) override;
	FFResult DeInitGL() override;

	FFResult SetFloatParameter( unsigned int index, float value ) override;
	float GetFloatParameter( unsigned int index ) override;
	char* GetTextParameter( unsigned int index ) override;
	/// LOAD-BEARING: the base class's stub fails, and a failed default deletes
	/// the instance -- so without this no real host can load the plugin.
	FFResult SetTextParameter( unsigned int index, const char* value ) override;
	FFResult SetTime( double time ) override;
	void SetBeatInfo( float bpm, float barPhase ) override;

	/// The 3D games' camera, and where it puts a point on the frame.
	struct Camera
	{
		V3 pos, right, up, forward;
		double focal = 1.0;
		int width = 1, height = 1;
		/// Pixels (x, y from the bottom left) and depth; depth <= 0 behind.
		V3 Project( V3 p ) const;
	};
	bool IsEffect() const
	{
		return isEffect;
	}
	unsigned int ParamCount() const
	{
		return isEffect ? PT_COUNT_ALL : PT_SOURCE_COUNT;
	}

	//-------------------------------------------------------------------
	// For the harness. Nothing in the plugin's own operation calls these.
	//-------------------------------------------------------------------
	/// Plan on the render thread, so a play starts on the frame it is asked
	/// for and every run is the same run.
	void SetSynchronousForTest( bool on )
	{
		synchronous = on;
	}
	void SetClockScaleForTest( double scale )
	{
		clockScale = scale;
	}
	/// Drive the wall clock the unit vote and the fallback read, in seconds
	/// (negative: the real one), so a harness can send milliseconds as Resolume
	/// does and have them voted on deterministically.
	void SetWallClockForTest( double seconds )
	{
		wallOverride = seconds;
	}
	double ClockScale() const
	{
		return clockScale;
	}
	/// Draws taken as the last instant drawn again (preview, output, thumbnails).
	int RepeatDrawsForTest() const
	{
		return repeatDraws;
	}
	/// 0 lit; 1 without lighting, glass or lamps; 2 the id picture (roulette:
	/// the number painted where each ray lands; the money wheel: the segment).
	void SetFlatForTest( int mode )
	{
		flat = mode;
	}
	const Play& CurrentPlay() const
	{
		return play;
	}
	double PlaybackSeconds() const
	{
		return clock - playStart;
	}
	int PlaysStarted() const
	{
		return playsStarted;
	}
	/// A play asked for and not yet showing (planning on the worker).
	bool PlanPendingForTest() const
	{
		return pendingTicket != 0;
	}
	int RestsSeen() const
	{
		return restsSeen;
	}
	const Transport& CurrentTransport() const
	{
		return transport;
	}
	Game CurrentGame() const;
	/// The wrong models, copied into every request (`--negative`).
	struct TestFlags
	{
		bool uniformVirtual = false;
		bool noWarp         = false;
		bool noShift        = false;
		bool shiftFrets     = false;
		bool biasedDraw     = false;
		double restitution  = -1.0;
		double reelOffset   = 0.0;///< stops added to every reel as drawn (--slots-readback's negative)
		bool noLabelShrink  = false;///< a wheel's labels at their largest (--wheel-geometry)
		int segmentsOffset  = 0;    ///< added to the Segments the shader is told (--wheel-geometry)
		bool drawPerSpin    = false;///< the file's Random draw redone every play (--wheel-draw)
		bool markedWinAny   = false;///< a file's every segment wins (--wheel-custom)
		bool onePegPerSegment = false;///< P = N, not about 54 (--wheel-custom)
		bool faceSwapAtOnce = false;///< a new wheel painted the moment a spin ends, before OnRest (--wheel-draw)
		bool alwaysReread   = false;///< the Wheel File read again whenever its path is set (--wheel-file)
	};
	TestFlags& Flags()
	{
		return flags;
	}
	const Shower& CurrentShower() const
	{
		return shower;
	}
	Shower& MutableShower()
	{
		return shower;
	}
	const GlyphAtlas& CurrentAtlas() const
	{
		return atlas;
	}
	const SymbolAtlas& CurrentSymbols() const
	{
		return SharedSymbols();
	}
	std::string FontFamily() const
	{
		return resolvedFamily;
	}
	int Credits() const
	{
		return credits;
	}
	int CrapsPoint() const
	{
		return crapsPoint;
	}
	/// The duration the next play would be given, as it would be given now.
	double DurationForTest() const
	{
		return PlayDuration();
	}
	/// The camera the last 3D frame was drawn with.
	const Camera& LastCamera() const
	{
		return lastCamera;
	}
	/// Fixed per-frame transport for the harness: bpm and bar phase.
	void SetTransportForTest( double bpm, double barPhase )
	{
		transport.SetBeatInfo( bpm, barPhase );
	}
	/// The plugin's clock and requests without a GL context: what a frame
	/// does before it draws (the offline checks of the Wheel File).
	void TickForTest( double dt )
	{
		Tick( dt, false );
	}
	/// The money wheel's face as it stands now (the next play's).
	std::shared_ptr< const wheel::Face > WheelFaceForTest() const
	{
		return wheelFace;
	}
	/// What the last Wheel File load said: empty, or why it fell back.
	std::string WheelFileStatus() const
	{
		return wheelFileStatus;
	}
	bool WheelFileLoaded() const
	{
		return wheelFileOk;
	}
	/// What the last Wheel File load logged, and whether as a warning.
	std::string WheelFileMessage() const
	{
		return wheelFileLogged;
	}
	bool WheelFileWarned() const
	{
		return wheelFileWarned;
	}
	/// How many times a Wheel File has actually been read.
	int WheelFileReads() const
	{
		return wheelFileReads;
	}
	/// The words the result board shows this frame; empty, none.
	std::string BoardText() const;
	/// The label fits last uploaded (--wheel-geometry reports the sizes).
	const std::vector< wheel::LabelFit >& LabelFitsForTest() const
	{
		return labelFits;
	}

private:
	bool IsRepeatDraw( double wallNow );
	void UpdateClock( double wallNow );
	void Tick( double dt, bool repeat );
	double PlayDuration() const;
	void StartPlay();
	void Relayout();
	void OnRest();
	void ResolveFont();
	void UploadAtlas();
	void UploadSymbols();
	void UpdateWheelFace();
	void UploadLabels( const std::shared_ptr< const wheel::Face >& face );

	slots::Request SlotsRequest() const;
	roulette::Request RouletteRequest() const;
	wheel::Request WheelRequest() const;
	craps::Request CrapsRequest() const;
	lottery::Request LotteryRequest() const;
	Play MakePlayFor( Game game, bool rest ) const;

	void SetCommonUniforms( ffglex::FFGLShader& shader, int width, int height, const FFGLTextureStruct* input );
	void SetTextUniforms( ffglex::FFGLShader& shader, std::vector< std::string > spans );
	Camera SetCamera( ffglex::FFGLShader& shader, int width, int height, double radius, double rise, V3 target, double lowerBy = 0.0 );
	void DrawSlots( ffglex::FFGLShader& shader, double t );
	void DrawRoulette( ffglex::FFGLShader& shader, double t, int width, int height );
	void DrawWheel( ffglex::FFGLShader& shader, double t );
	void DrawCraps( ffglex::FFGLShader& shader, double t, int width, int height );
	void DrawLottery( ffglex::FFGLShader& shader, double t, int width, int height );
	void DrawShowerPieces( int width, int height, GLint hostFbo, const GLint* hostViewport );
	void CompositeShower( int width, int height, GLint hostFbo, const GLint* hostViewport );

	const bool isEffect;
	float params[ PT_COUNT_ALL ] = {};

	ffglex::FFGLShader programs[ static_cast< int >( Game::Count ) ];
	ffglex::FFGLShader showerProgram, compositeProgram;
	ffglex::FFGLScreenQuad quad;
	GLuint atlasTexture = 0, symbolTexture = 0, blankTexture = 0, ballTexture = 0, labelTexture = 0;
	GLuint showerFbo = 0, showerColour = 0, showerDepth = 0, showerVao = 0, showerVbo = 0, quadVbo = 0;
	int showerWidth = 0, showerHeight = 0;

	//Time. Resolume has sent both seconds and milliseconds (see boreal).
	double hostTime = -1.0, lastRawTime = -1.0, lastWallTime = -1.0, wallStart = -1.0;
	double clockScale = 0.0;
	double wallOverride = -1.0;
	int repeatRun = 0, repeatDraws = 0;
	bool counted = false;///< a draw has been counted (not taken as a repeat) yet
	int secondsVotes = 0, millisVotes = 0;
	double now = 0.0, lastNow = -1.0;
	double clock = 0.0;///< seconds of plugin time, monotonic, frame-relative
	double frameDt = 1.0 / 60.0;
	Transport transport;
	Camera lastCamera;

	//Playing.
	Play play;
	double playStart       = 0.0;
	double pendingPressed  = 0.0;///< clock when the pending plan's Play was pressed
	double lastPlayRequest = -1e30;
	uint32_t playIndex     = 0;
	int playPresses        = 0;
	bool playHeld          = false;
	bool autoWas           = false;
	int playsStarted       = 0;
	int restsSeen          = 0;
	bool restHandled       = true;
	bool synchronous       = false;
	bool laidOut           = false;
	int layoutGame         = -1;
	float layoutKey[ 6 ]   = {};
	PlanWorker worker;
	uint64_t pendingTicket = 0;///< the worker's job whose play is wanted next; 0 for none
	TestFlags flags;
	int flat = 0;

	//What carries from play to play.
	std::array< double, slots::kMaxReels > reelStops {};
	int credits         = 100;
	int winFrom         = 0;
	double winSince     = -1e30;///< clock at the last win, for the meter's count-up and the banner
	int crapsPoint      = 0;
	double rotorAngle   = 0.0, rotorSpeed = 0.0;///< the roulette rotor between plays
	double wheelAngle   = 0.0;
	std::vector< int > lotteryShown;

	//The shower.
	Shower shower;
	int showerPresses = 0;
	bool showerHeld   = false;

	//Text.
	Typeface typeface;
	GlyphAtlas atlas;///< the reel symbols' atlas is SharedSymbols(), painted once per process
	bool fontDirty = true, atlasUploadDirty = true, symbolsUploadDirty = true;
	bool fontNameSet = false;
	std::string fontFilePath, fontName, resolvedFamily;
	int atlasGeneration = 0;

	//The money wheel's face (jackpot#1). The path is set under textMutex;
	//the file is read lazily on the render thread when it is set (again).
	struct FaceKey
	{
		int segments = 0, lines = 0, shortFile = 0, generation = 0;
		uint32_t seed = 0, salt = 0;
		bool operator==( const FaceKey& o ) const
		{
			return segments == o.segments && lines == o.lines && shortFile == o.shortFile && generation == o.generation && seed == o.seed && salt == o.salt;
		}
	};
	std::string wheelFilePath;
	bool wheelFileDirty = false;
	wheel::FileContents wheelFile;
	bool wheelFileOk    = false;
	int wheelFileGeneration = 0;
	std::string wheelFileStatus, wheelFileLogged;
	bool wheelFileWarned = false;
	int wheelFileReads   = 0;
	std::string wheelFileReadPath;    ///< the path last read, and its size and time then
	files::FileStamp wheelFileStamp;
	bool wheelFileStamped = false;
	FaceKey faceKey;
	bool faceKeySet = false;
	std::shared_ptr< const wheel::Face > wheelFace;
	std::shared_ptr< const wheel::Face > labelsFace;///< the face the label texture holds
	int labelsAtlasGeneration = -1;
	bool labelsNoShrink       = false;
	std::vector< wheel::LabelFit > labelFits;

	mutable std::mutex textMutex;
	char textReturn[ 1024 ] = {};
};

} // namespace jackpot
