// The player's camera, moved here every rendered frame instead of by the game at its
// own frame rate (-BW1NativeCamera).
//
// The game still gets all the input and still runs its own camera code, but each of
// its frames is given our pose instead of what that code came up with (see
// crates/bw1-bridge/src/camera.rs). What it came up with tells us when the game has
// a camera move of its own to make, one we do not make ourselves: then it has the
// camera, and we show its camera as before, until it has come to rest.
#pragma once

#include "CoreMinimal.h"
#include "BW1Bridge.h"

/** Where a camera is and what it looks at, in Unreal space. */
struct FBW1Pose
{
	FVector Eye = FVector::ZeroVector;
	FVector Focus = FVector::ZeroVector;

	static FBW1Pose Lerp(const FBW1Pose& A, const FBW1Pose& B, double Alpha)
	{
		return { FMath::Lerp(A.Eye, B.Eye, Alpha), FMath::Lerp(A.Focus, B.Focus, Alpha) };
	}
};

class BW1_API FBW1NativeCamera
{
public:
	/** What the camera asks of the world it moves in. */
	struct FGround
	{
		/** Where a ray first meets the land or the sea, if it does. */
		TFunction<bool(const FVector& From, const FVector& Direction, FVector& OutHit)> Trace;
		/** The height of the land, or of the sea where that is higher, at a place. */
		TFunction<double(double X, double Y)> Height;
	};

	/** Who moves the camera. */
	enum class EAuthority
	{
		/** The game: a script, a flight, a fight, or a move of its own that we do not make. */
		Game,
		/** We do. */
		Native,
	};

	enum class EKey
	{
		Left,
		Right,
		Up,
		Down,
	};

	/** What a frame has to go on. */
	struct FFrame
	{
		double Now = 0.0;
		double DeltaSeconds = 0.0;
		/** The cursor in the game's picture, 0 to 1 from its top left, if it is over it. */
		TOptional<FVector2D> Cursor;
		/** The game's horizontal field of view, and the picture's width over its height. */
		float FovDeg = 70.f;
		float Aspect = 4.f / 3.f;
		/** The game's camera as it would be shown without us. */
		FBW1Pose Game;
		/** The game's newest frame, and what its camera did in it, if that is known. */
		uint64 GameFrame = 0;
		const FBW1CameraLinkRaw* Link = nullptr;
	};

	/** What a frame comes to. */
	struct FShown
	{
		/** The camera to show. */
		FBW1Pose Pose;
		/** The pose to give the game, named by Sample, if we have the camera. */
		bool bDrive = false;
		uint32 Sample = 0;
	};

	FGround Ground;

	/** The sea's surface and how far above it the camera stays, in cm. */
	double SeaLevel = 0.0;
	double AboveSea = 120.0;

	/**
	 * Input, as it arrives. The game gets it all too. bLandUnderHand: the game has
	 * said that the left button takes hold of the land where the hand is.
	 */
	void Button(int32 Button, bool bDown, const TOptional<FVector2D>& Cursor, bool bLandUnderHand, double Now);
	void Wheel(int32 Notches, double Now);
	void Key(EKey Key, bool bDown);
	/** Any other key going down or up. */
	void OtherInput();

	/** Move the camera on by a frame. */
	FShown Tick(const FFrame& Frame);

	/** Forget everything: the game has the camera until it is seen at rest again. */
	void Reset();

	EAuthority GetAuthority() const { return Authority; }
	/** Why the game has the camera, for the statistics line. */
	const TCHAR* GetReason() const { return Reason; }
	/** How long the game took to draw a frame with a pose we sent, lately, in seconds. */
	double GetSyncDelay() const { return SyncDelay; }

	/** The ray from the camera through a point of the picture. */
	static FVector CursorRay(const FBW1Pose& Pose, const FVector2D& Cursor, float FovDeg, float Aspect);

private:
	/** The camera as what it looks at and where it is from there. */
	struct FRig
	{
		FVector Focus = FVector::ZeroVector;
		/** Of the way from the focus to the eye, in degrees; the pitch is up from level. */
		double Yaw = 0.0;
		double Pitch = 45.0;
		double Distance = 10000.0;

		FVector Eye() const;
		FBW1Pose Pose() const { return { Eye(), Focus }; }
		static FRig From(const FBW1Pose& Pose);
	};

	/** A pose we sent, and the cursor with it. */
	struct FSent
	{
		uint32 Sample = 0;
		double Time = 0.0;
		FBW1Pose Pose;
		TOptional<FVector2D> Cursor;
	};

	void TakeLink(const FFrame& Frame);
	/** The left button is down at Cursor: note the land under it, and take hold if the hand is sure to. */
	void GrabLand(const TOptional<FVector2D>& Cursor, bool bSure);
	void ToGame(const TCHAR* Why, const FFrame& Frame);
	void ToNative(const FBW1Pose& From, const FFrame& Frame);
	/** Start a turn or a zoom: look at the land in the middle of the picture from now on. */
	void BeginMove();
	void Turn(double DeltaYaw, double DeltaPitch);
	void Zoom(double LogFactor);
	void Drag(const FFrame& Frame);
	/** Keep the camera off the land and the sea and under the game's ceiling. */
	void Constrain();
	const FSent* FindSent(uint32 Sample) const;

	EAuthority Authority = EAuthority::Game;
	const TCHAR* Reason = TEXT("starting");
	FRig Rig;
	/** The camera moves the game allows the player (see FBW1CameraLinkRaw::Features). */
	uint32 Features = 0;
	uint64 LinkSerial = 0;
	/** The game's own camera, frame after frame: how often it has wanted to move, and how often not. */
	int32 GameMoving = 0;
	int32 GameStill = 0;
	/** When we last moved the camera ourselves. */
	double LastMoved = -1e9;

	/** Turning and zooming still to be done, eased in over a few frames. */
	double PendingYaw = 0.0;
	double PendingPitch = 0.0;
	double PendingZoom = 0.0;
	/** A turn or zoom is under way, and whether it turns about the eye (looking at no land). */
	bool bMoving = false;
	bool bAboutEye = false;
	/** The pitch, distance and height above the focus a turn began with. */
	double TurnPitch = 0.0;
	double TurnDistance = 0.0;
	double TurnHeight = 0.0;

	bool bKeys[4] = { false, false, false, false };
	bool bMiddleDown = false;
	/** The picture's field of view and shape in the last frame. */
	float LastFov = 70.f;
	float LastAspect = 4.f / 3.f;
	/** The middle button turns the camera, from where the cursor last was. */
	bool bTurning = false;
	TOptional<FVector2D> TurnCursor;

	/** The left button is down and may have hold of the land: where, and since which game frame. */
	bool bLeftDown = false;
	bool bDragging = false;
	FVector DragPoint = FVector::ZeroVector;
	bool bDragPoint = false;
	int32 DragLinks = 0;
	/** How fast the land was last dragged, which it glides on with when let go. */
	FVector Glide = FVector::ZeroVector;

	/**
	 * The highest the game lets the camera be, in cm, once it has shown it: the game
	 * brings a camera that is higher back down itself (see ToNative).
	 */
	double Ceiling = 1e9;
	/** Where we were when the game took the camera to move it itself. */
	TOptional<FBW1Pose> Yielded;
	/** The last thing the player did was to zoom out. */
	bool bZoomedOutLast = false;

	/** What is shown eases over from this when the camera changes hands. */
	FBW1Pose BlendFrom;
	double BlendStart = -1e9;
	FBW1Pose LastShown;
	bool bShown = false;

	uint32 NextSample = 1;
	TArray<FSent> Sent;
	double SyncDelay = 0.0;
};
