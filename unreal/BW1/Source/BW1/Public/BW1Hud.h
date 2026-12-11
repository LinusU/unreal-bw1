// What the game shows over its picture (cinematic bars, subtitles, "Continue",
// the tooltip by the hand), drawn in our own font. The bridge reads it from the
// game (crates/bw1-bridge/src/hud.rs); the mouse pictures and arrows are the game's
// own images.
#pragma once

#include "CoreMinimal.h"
#include "BW1Bridge.h"

class UCanvas;
class UTexture2D;

class BW1_API FBW1Hud
{
public:
	/** Load the game's mouse pictures and arrows from its Data/Textures folder; Keep holds on to them. */
	void Load(const FString& GameRoot, TArray<TObjectPtr<UTexture2D>>& Keep);
	void Set(const FBW1HudRaw& InState);
	void Clear();
	/** Draw the prompts by the hand this far (in the game's pixels) from where the game had them. */
	void SetHandShift(const FVector2D& Shift) { HandShift = Shift; }
	/** Where a point of the world is on the canvas, if in front of the camera. */
	using FProject = TFunctionRef<bool(const FVector& World, FVector2D& OnCanvas)>;
	/** How high the ground is at a point of the map. */
	using FGround = TFunctionRef<double(double X, double Y)>;
	/** Draw over the game's picture, which fills Rect (in canvas units). */
	void Draw(UCanvas* Canvas, const FBox2D& Rect, double Seconds, FProject Project, FGround Ground);

private:
	FBW1HudRaw State = {};
	FVector2D HandShift = FVector2D::ZeroVector;
	/**
	 * A ball of fire's way across the sky. The game moves it a step at a time, and
	 * the camera is blended from step to step; so is the ball, or it would stutter
	 * across a smooth picture. The steps it has taken are its tail.
	 */
	struct FGlow
	{
		struct FStep
		{
			double Time;
			FVector At;
		};
		/** Newest last. */
		TArray<FStep> Steps;
	};
	TArray<FGlow> Glows;
	/** Where a ball is now: between its last two steps as the camera is. */
	static FVector Blended(const FGlow& Glow, double Now);
	/** 4x4 pictures of the mouse, 64x64 each. */
	UTexture2D* Mouse = nullptr;
	/** Holds the yellow arrows, among other things. */
	UTexture2D* Atmos = nullptr;
};
