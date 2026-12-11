#include "BW1NativeCamera.h"

DEFINE_LOG_CATEGORY_STATIC(LogBW1Camera, Log, All);

namespace
{
	// How the game's own camera answers its controls, measured in the game (v1.20)
	// by giving it input and watching where its camera went.

	/** A notch of the wheel brings the camera this much of the way in to its focus. */
	constexpr double WheelFactor = 0.847;
	/** Degrees per pixel of the game's 800×600 picture that the middle button is dragged. */
	constexpr double TurnPerPixel = 0.43;
	constexpr double PitchPerPixel = 0.2;
	const FVector2D GamePixels(800.0, 600.0);
	/** Degrees a second the left and right keys turn the camera. */
	constexpr double KeyTurn = 90.0;
	/** How fast the up and down keys zoom: the distance falls to 1/e in this many seconds' reciprocal. */
	constexpr double KeyZoom = 1.0;
	/** How far the camera looks up from below its focus and down from above it, in degrees. */
	constexpr double MinPitch = -30.0;
	constexpr double MaxPitch = 78.75;
	/** The nearest the camera comes to its focus, in cm. */
	constexpr double MinDistance = 300.0;
	/** The game keeps its camera 1 m off the land; we keep a little more, so it never has to. */
	constexpr double Clearance = 150.0;

	// How it feels here.

	/** Seconds for a turn or a zoom to do most of what was asked: short, to take the steps out of it. */
	constexpr double TurnEase = 0.045;
	constexpr double ZoomEase = 0.09;
	/** Seconds the land glides on for when let go of. */
	constexpr double GlideEase = 0.2;
	/** Below this pitch the camera looks about from where it is rather than round its focus. */
	constexpr double LowPitch = 8.0;
	/** Seconds for what is shown to ease over when the camera changes hands. */
	constexpr double BlendSeconds = 0.25;

	// Telling whose move it is.

	/** Seconds after a move of ours in which the game's camera wanting to move is its answer to the same input. */
	constexpr double Grace = 0.3;
	/** Game frames in a row its camera must want to move for it to be given the camera, and be still to give it back. */
	constexpr int32 MovingFrames = 2;
	constexpr int32 StillFrames = 3;
	/** Game frames to wait for the game to take hold of the land after the button went down. */
	constexpr int32 DragFrames = 6;

	// FBW1CameraLinkRaw::Features.
	constexpr uint32 FeaturePitch = 1;
	constexpr uint32 FeatureTurn = 2;
	constexpr uint32 FeatureZoom = 4;
	constexpr uint32 FeatureDrag = 8;
	constexpr uint32 FeatureMiddle = 0x20;
	/** The game's camera has hold of the land (FBW1CameraLinkRaw::Hand). */
	constexpr uint32 HandHoldsLand = 3;

	FVector FromRaw(const float V[3])
	{
		return FVector(V[0], V[1], V[2]);
	}

	/** How much of the way an ease of Seconds gets in a frame of Dt. */
	double Ease(double Dt, double Seconds)
	{
		return 1.0 - FMath::Exp(-Dt / Seconds);
	}
}

FVector FBW1NativeCamera::FRig::Eye() const
{
	const double P = FMath::DegreesToRadians(Pitch), Y = FMath::DegreesToRadians(Yaw);
	return Focus + FVector(FMath::Cos(P) * FMath::Cos(Y), FMath::Cos(P) * FMath::Sin(Y), FMath::Sin(P)) * Distance;
}

FBW1NativeCamera::FRig FBW1NativeCamera::FRig::From(const FBW1Pose& Pose)
{
	FRig R;
	const FVector Back = Pose.Eye - Pose.Focus;
	R.Focus = Pose.Focus;
	R.Distance = FMath::Max(Back.Size(), 1.0);
	R.Yaw = FMath::RadiansToDegrees(FMath::Atan2(Back.Y, Back.X));
	R.Pitch = FMath::RadiansToDegrees(FMath::Asin(FMath::Clamp(Back.Z / R.Distance, -1.0, 1.0)));
	return R;
}

FVector FBW1NativeCamera::CursorRay(const FBW1Pose& Pose, const FVector2D& Cursor, float FovDeg, float Aspect)
{
	const FVector Forward = (Pose.Focus - Pose.Eye).GetSafeNormal();
	// As the view is: never rolled.
	const FRotationMatrix View(Forward.Rotation());
	const double Half = FMath::Tan(FMath::DegreesToRadians(FovDeg * 0.5));
	return (Forward
		+ View.GetUnitAxis(EAxis::Y) * ((2.0 * Cursor.X - 1.0) * Half)
		+ View.GetUnitAxis(EAxis::Z) * ((1.0 - 2.0 * Cursor.Y) * Half / FMath::Max(Aspect, 0.1f))).GetSafeNormal();
}

void FBW1NativeCamera::Reset()
{
	const FGround KeptGround = MoveTemp(Ground);
	const double KeptSea = SeaLevel, KeptAbove = AboveSea;
	*this = FBW1NativeCamera();
	Ground = KeptGround;
	SeaLevel = KeptSea;
	AboveSea = KeptAbove;
}

void FBW1NativeCamera::OtherInput()
{
	bZoomedOutLast = false;
}

void FBW1NativeCamera::Button(int32 Button, bool bDown, const TOptional<FVector2D>& Cursor, bool bLandUnderHand, double Now)
{
	bZoomedOutLast = false;
	if (Button == 0)
	{
		bLeftDown = bDown;
		if (bDown)
		{
			Glide = FVector::ZeroVector;
			GrabLand(Cursor, bLandUnderHand);
		}
		else
		{
			if (bDragging)
			{
				LastMoved = Now;
			}
			else
			{
				Glide = FVector::ZeroVector;
			}
			bDragging = bDragPoint = false;
		}
	}
	else if (Button == 2)
	{
		bMiddleDown = bDown;
		bTurning = bDown && Authority == EAuthority::Native && (Features & FeatureMiddle) != 0;
		TurnCursor = Cursor;
	}
}

void FBW1NativeCamera::GrabLand(const TOptional<FVector2D>& Cursor, bool bSure)
{
	bDragging = bDragPoint = false;
	DragLinks = 0;
	if (Authority != EAuthority::Native || !(Features & FeatureDrag) || !Cursor || !bShown || !Ground.Trace)
	{
		return;
	}
	// The land under the hand as it is shown now. Whether the hand takes hold of it
	// is the game's to say (it may pick something up instead). If it has said so
	// already the land moves at once, and else when it does: see TakeLink.
	bDragPoint = Ground.Trace(LastShown.Eye, CursorRay(LastShown, *Cursor, LastFov, LastAspect), DragPoint);
	bDragging = bDragPoint && bSure;
}

void FBW1NativeCamera::Wheel(int32 Notches, double Now)
{
	bZoomedOutLast = Notches < 0;
	if (Authority == EAuthority::Native && (Features & FeatureZoom))
	{
		PendingZoom += Notches * FMath::Loge(WheelFactor);
		LastMoved = Now;
	}
}

void FBW1NativeCamera::Key(EKey Key, bool bDown)
{
	bZoomedOutLast = Key == EKey::Down;
	bKeys[int32(Key)] = bDown;
}

const FBW1NativeCamera::FSent* FBW1NativeCamera::FindSent(uint32 Sample) const
{
	for (int32 i = Sent.Num() - 1; i >= 0; --i)
	{
		if (Sent[i].Sample == Sample)
		{
			return &Sent[i];
		}
	}
	return nullptr;
}

void FBW1NativeCamera::ToGame(const TCHAR* Why, const FFrame& Frame)
{
	Authority = EAuthority::Game;
	Reason = Why;
	UE_LOG(LogBW1Camera, Log, TEXT("The game has the camera: %s"), Why);
	if (bShown)
	{
		BlendFrom = LastShown;
		BlendStart = Frame.Now;
	}
	PendingYaw = PendingPitch = PendingZoom = 0.0;
	bMoving = bTurning = bDragging = bDragPoint = false;
	Glide = FVector::ZeroVector;
	GameMoving = GameStill = 0;
}

void FBW1NativeCamera::ToNative(const FBW1Pose& From, const FFrame& Frame)
{
	Authority = EAuthority::Native;
	Reason = TEXT("");
	// From what is on screen, so the first pose the game gets is the one shown.
	Rig = FRig::From(bShown ? LastShown : From);
	BlendStart = -1e9;
	PendingYaw = PendingPitch = PendingZoom = 0.0;
	bMoving = false;
	Glide = FVector::ZeroVector;
	GameMoving = GameStill = 0;
	LastMoved = -1e9;

	// We zoomed out, the player did nothing more, and the game took the camera and
	// brought it down: that is as high as it lets the camera be. It may also turn
	// out to let it be higher.
	const double Height = Rig.Eye().Z;
	if (Yielded && bZoomedOutLast && Yielded->Eye.Z - Height > 20.0)
	{
		Ceiling = Height;
	}
	Ceiling = FMath::Max(Ceiling, Height);
	Yielded.Reset();
	UE_LOG(LogBW1Camera, Log, TEXT("We have the camera, at %s looking at %s; it may be %.0f cm high"), *Rig.Eye().ToCompactString(), *Rig.Focus.ToCompactString(), Ceiling);

	// Buttons that went down while the game had the camera count from here.
	bTurning = bMiddleDown && (Features & FeatureMiddle) != 0;
	TurnCursor = Frame.Cursor;
	if (bLeftDown)
	{
		GrabLand(Frame.Cursor, /*bSure=*/false);
	}
}

void FBW1NativeCamera::TakeLink(const FFrame& Frame)
{
	const FBW1CameraLinkRaw& L = *Frame.Link;
	LinkSerial = L.Serial;
	Features = L.Features;
	if (const FSent* S = L.Applied ? FindSent(L.Applied) : nullptr)
	{
		const double Delay = Frame.Now - S->Time;
		SyncDelay = SyncDelay == 0.0 ? Delay : FMath::Lerp(SyncDelay, Delay, 0.1);
	}
	// Where the game's own camera code wanted the camera, against where the frame
	// began: the same unless it has a move to make. (Its arithmetic leaves it a
	// couple of millimetres off at most.)
	const FVector FromEye = FromRaw(L.FromEye), FromFocus = FromRaw(L.FromFocus);
	// The game slides what it looks at along the line of sight to where its own land
	// is, which is not quite where ours is and changes nothing in the picture: only
	// a focus moving across the view is a move.
	const FVector Sight = (FromFocus - FromEye).GetSafeNormal();
	const FVector FocusMove = FromRaw(L.WantedFocus) - FromFocus;
	const double Wanted = FMath::Max((FromRaw(L.WantedEye) - FromEye).Size(), (FocusMove - Sight * FocusMove.Dot(Sight)).Size());
	const bool bWantsToMove = Wanted > 3.0 + (FromEye - FromFocus).Size() * 2e-4;

	if (Authority == EAuthority::Game)
	{
		GameStill = L.Drivable && !bWantsToMove ? GameStill + 1 : 0;
		if (GameStill >= StillFrames)
		{
			ToNative({ FromRaw(L.WantedEye), FromRaw(L.WantedFocus) }, Frame);
		}
		return;
	}
	if (!L.Drivable)
	{
		ToGame(TEXT("the game holds it"), Frame);
		return;
	}
	// Past where it lets the camera be, the game draws it back in along the line of
	// sight. We have just zoomed out, so that is where we went too far: let it.
	const FVector EyeMove = FromRaw(L.WantedEye) - FromEye;
	if (bZoomedOutLast && bWantsToMove && EyeMove.Dot(Sight) > 0.7 * EyeMove.Size())
	{
		Yielded = Rig.Pose();
		ToGame(TEXT("it is as far out as the game lets it"), Frame);
		return;
	}
	if (bLeftDown && bDragPoint && !bDragging)
	{
		if (L.Hand == HandHoldsLand)
		{
			bDragging = true;
			DragLinks = 0;
		}
		else if (++DragLinks > DragFrames)
		{
			// The click was for something else.
			bDragPoint = false;
		}
	}
	else if (bDragging)
	{
		DragLinks = L.Hand == HandHoldsLand ? 0 : DragLinks + 1;
		if (DragLinks > DragFrames)
		{
			bDragging = bDragPoint = false;
			Glide = FVector::ZeroVector;
		}
	}
	const bool bOurs = bDragging || Frame.Now - LastMoved < Grace;
	GameMoving = bWantsToMove && !bOurs ? GameMoving + 1 : 0;
	UE_CLOG(bWantsToMove && !bOurs, LogBW1Camera, Verbose, TEXT("The game's camera wants to move %.1f cm (eye %s, focus %s), %.2f s after ours last did; hand %u, buttons %u"),
		Wanted, *(FromRaw(L.WantedEye) - FromEye).ToCompactString(), *(FromRaw(L.WantedFocus) - FromFocus).ToCompactString(), Frame.Now - LastMoved, L.Hand, L.Buttons);
	if (GameMoving >= MovingFrames)
	{
		Yielded = Rig.Pose();
		ToGame(TEXT("the game moves it"), Frame);
	}
}

void FBW1NativeCamera::BeginMove()
{
	bMoving = true;
	bAboutEye = true;
	const FVector Eye = Rig.Eye();
	FVector Hit;
	if (Rig.Pitch >= LowPitch && Ground.Trace && Ground.Trace(Eye, (Rig.Focus - Eye).GetSafeNormal(), Hit))
	{
		// The same view, about the land in the middle of it.
		const double Distance = (Hit - Eye).Size();
		if (Distance >= MinDistance * 0.5)
		{
			Rig.Focus = Hit;
			Rig.Distance = Distance;
			bAboutEye = false;
		}
	}
	TurnPitch = Rig.Pitch;
	TurnDistance = Rig.Distance;
	TurnHeight = Rig.Distance * FMath::Sin(FMath::DegreesToRadians(Rig.Pitch));
}

void FBW1NativeCamera::Turn(double DeltaYaw, double DeltaPitch)
{
	const double NewPitch = FMath::Clamp(Rig.Pitch + DeltaPitch, MinPitch, MaxPitch);
	bAboutEye |= NewPitch < LowPitch;
	if (bAboutEye)
	{
		// Look about from where the camera is: near level there is no land in the
		// middle of the view to go round.
		const FVector Eye = Rig.Eye();
		Rig.Yaw += DeltaYaw;
		Rig.Pitch = NewPitch;
		Rig.Focus += Eye - Rig.Eye();
	}
	else
	{
		// Round the focus. Looking further down the camera keeps its height, as the
		// game's does, and looking up from where the turn began it keeps its distance.
		Rig.Yaw += DeltaYaw;
		Rig.Pitch = NewPitch;
		Rig.Distance = NewPitch >= TurnPitch
			? FMath::Max(TurnHeight / FMath::Sin(FMath::DegreesToRadians(NewPitch)), MinDistance)
			: TurnDistance;
	}
	Rig.Yaw = FRotator::NormalizeAxis(Rig.Yaw);
}

void FBW1NativeCamera::Zoom(double LogFactor)
{
	if (LogFactor == 0.0)
	{
		return;
	}
	double Distance = FMath::Max(Rig.Distance * FMath::Exp(LogFactor), MinDistance);
	const double Sine = FMath::Sin(FMath::DegreesToRadians(Rig.Pitch));
	if (LogFactor > 0.0 && Sine > 0.01)
	{
		// No higher than the game lets it be, and never brought down for it here.
		Distance = FMath::Min(Distance, FMath::Max((Ceiling - Rig.Focus.Z) / Sine, Rig.Distance));
	}
	if (FMath::IsNearlyEqual(Distance, Rig.Distance, 0.01))
	{
		// As far as it goes.
		PendingZoom = 0.0;
		return;
	}
	const double Scale = Distance / Rig.Distance;
	Rig.Distance = Distance;
	TurnDistance *= Scale;
	TurnHeight *= Scale;
}

void FBW1NativeCamera::Drag(const FFrame& Frame)
{
	const double Dt = Frame.DeltaSeconds;
	if (bDragging && bDragPoint && Frame.Cursor)
	{
		// Move the camera over the land so the point taken hold of is under the
		// cursor again: where the cursor's ray now crosses that point's height.
		const FBW1Pose Pose = Rig.Pose();
		const FVector Ray = CursorRay(Pose, *Frame.Cursor, Frame.FovDeg, Frame.Aspect);
		if (Ray.Z < -0.02 && Pose.Eye.Z > DragPoint.Z)
		{
			const FVector Under = Pose.Eye + Ray * ((DragPoint.Z - Pose.Eye.Z) / Ray.Z);
			FVector Move = DragPoint - Under;
			Move.Z = 0.0;
			// A cursor near the horizon points very far away.
			Move = Move.GetClampedToMaxSize(FMath::Max(Rig.Distance, 1000.0) * 20.0 * Dt);
			Rig.Focus += Move;
			if (Dt > 1e-4)
			{
				Glide = FMath::Lerp(Glide, Move / Dt, Ease(Dt, 0.06));
			}
			if (!Move.IsNearlyZero(0.5))
			{
				LastMoved = Frame.Now;
			}
		}
	}
	else if (!bLeftDown && !Glide.IsNearlyZero(1.0))
	{
		Rig.Focus += Glide * Dt;
		Glide *= FMath::Exp(-Dt / GlideEase);
		LastMoved = Frame.Now;
	}
	else
	{
		Glide = FVector::ZeroVector;
	}
}

void FBW1NativeCamera::Constrain()
{
	const FVector Eye = Rig.Eye();
	double Floor = SeaLevel + AboveSea;
	if (Ground.Height)
	{
		// The land under the camera and just round it, so no ridge is met by surprise.
		constexpr double Reach = 200.0;
		const FVector2D Round[] = { { 0.0, 0.0 }, { Reach, 0.0 }, { -Reach, 0.0 }, { 0.0, Reach }, { 0.0, -Reach } };
		for (const FVector2D& At : Round)
		{
			Floor = FMath::Max(Floor, Ground.Height(Eye.X + At.X, Eye.Y + At.Y) + Clearance);
		}
	}
	if (Eye.Z < Floor)
	{
		// Up with what it looks at, as the game lifts its camera: the view keeps its direction.
		Rig.Focus.Z += Floor - Eye.Z;
	}
}

FBW1NativeCamera::FShown FBW1NativeCamera::Tick(const FFrame& Frame)
{
	LastFov = Frame.FovDeg;
	LastAspect = Frame.Aspect;
	if (Frame.Link && Frame.Link->Serial != LinkSerial)
	{
		TakeLink(Frame);
	}
	// The game has stopped setting its camera where we can reach it (a menu, a film).
	if (Authority == EAuthority::Native && (!Frame.Link || Frame.GameFrame > Frame.Link->Frame + 2))
	{
		ToGame(TEXT("the game is elsewhere"), Frame);
	}

	FShown Out;
	if (Authority == EAuthority::Native)
	{
		const double Dt = FMath::Clamp(Frame.DeltaSeconds, 0.0, 0.1);
		if (bTurning)
		{
			if (Frame.Cursor && TurnCursor)
			{
				const FVector2D Dragged = (*Frame.Cursor - *TurnCursor) * GamePixels;
				PendingYaw += Features & FeatureTurn ? Dragged.X * TurnPerPixel : 0.0;
				PendingPitch += Features & FeaturePitch ? Dragged.Y * PitchPerPixel : 0.0;
			}
			if (Frame.Cursor)
			{
				TurnCursor = Frame.Cursor;
			}
		}
		if (Features & FeatureTurn)
		{
			PendingYaw += (int32(bKeys[int32(EKey::Left)]) - int32(bKeys[int32(EKey::Right)])) * KeyTurn * Dt;
		}
		if (Features & FeatureZoom)
		{
			PendingZoom -= (int32(bKeys[int32(EKey::Up)]) - int32(bKeys[int32(EKey::Down)])) * KeyZoom * Dt;
		}
		if (FMath::Abs(PendingYaw) + FMath::Abs(PendingPitch) > 1e-3 || FMath::Abs(PendingZoom) > 1e-4)
		{
			if (!bMoving)
			{
				BeginMove();
			}
			const double TurnNow = Ease(Dt, TurnEase), ZoomNow = Ease(Dt, ZoomEase);
			const double Yaw = PendingYaw * TurnNow, Pitch = PendingPitch * TurnNow, Log = PendingZoom * ZoomNow;
			PendingYaw -= Yaw;
			PendingPitch -= Pitch;
			PendingZoom -= Log;
			Turn(Yaw, Pitch);
			Zoom(Log);
			LastMoved = Frame.Now;
		}
		else
		{
			PendingYaw = PendingPitch = PendingZoom = 0.0;
			bMoving = false;
		}
		FFrame Step = Frame;
		Step.DeltaSeconds = Dt;
		Drag(Step);
		Constrain();

		Out.Pose = Rig.Pose();
		Out.bDrive = true;
		Out.Sample = NextSample;
		NextSample = NextSample == MAX_uint32 ? 1 : NextSample + 1;
		if (Sent.Num() >= 256)
		{
			Sent.RemoveAt(0, 128, EAllowShrinking::No);
		}
		Sent.Add({ Out.Sample, Frame.Now, Out.Pose, Frame.Cursor });
	}
	else
	{
		Out.Pose = Frame.Game;
		const double T = (Frame.Now - BlendStart) / BlendSeconds;
		if (T < 1.0)
		{
			Out.Pose = FBW1Pose::Lerp(BlendFrom, Out.Pose, FMath::SmoothStep(0.0, 1.0, T));
		}
	}
	LastShown = Out.Pose;
	bShown = true;
	return Out;
}
