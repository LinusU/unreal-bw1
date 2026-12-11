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
	void Set(const FBW1HudRaw& InState) { State = InState; }
	void Clear() { FMemory::Memzero(State); }
	/** Draw over the game's picture, which fills Rect (in canvas units). */
	void Draw(UCanvas* Canvas, const FBox2D& Rect, double Seconds) const;

private:
	FBW1HudRaw State = {};
	/** 4x4 pictures of the mouse, 64x64 each. */
	UTexture2D* Mouse = nullptr;
	/** Holds the yellow arrows, among other things. */
	UTexture2D* Atmos = nullptr;
};
