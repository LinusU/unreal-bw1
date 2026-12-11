// Loads the Rust bridge library (crates/bw1-bridge) that runs Black & White in
// Drydock, and wraps its C ABI. Layouts here must match crates/bw1-bridge/src/ffi.rs.
#pragma once

#include "CoreMinimal.h"

extern "C"
{
	struct FBW1CameraRaw
	{
		float Eye[3];
		float Focus[3];
		float FovDeg;
		float NearCm;
	};

	struct FBW1EntityRaw
	{
		uint32 Id;
		int32 Mesh;
		uint32 ObjectType;
		/** Bit 0: draped over the terrain. Bit 1: drawn posed instead (see FBW1Bridge::Posed). */
		uint32 Flags;
		/** Lower the object by this (negative) fraction of its mesh's height. */
		float Sink;
		float AxisX[3];
		float AxisY[3];
		float AxisZ[3];
		float Origin[3];
		/** How much of its height is drawn, from the bottom of its mesh up (1: all). */
		float Cut;
		/** The colour it is drawn in instead of its mesh's (sRGB), if alpha is not 0. */
		float Colour[4];
	};

	/** A vertex of the player's hand, posed, in world space. */
	struct FBW1HandVertexRaw
	{
		float Position[3];
		float Normal[3];
		float UV[2];
	};

	/** An animated object as the game poses it this frame. */
	struct FBW1PosedRaw
	{
		/** The entity it is. */
		uint32 Id;
		/** Its mesh index (for its material), and a number that changes only when its triangles do. */
		int32 Mesh;
		uint32 Topology;
		uint32 VertexCount;
		uint32 IndexCount;
		const FBW1HandVertexRaw* Vertices;
		const uint32* Indices;
	};

	/** A subtitle line. */
	struct FBW1LineRaw
	{
		/** UTF-16, NUL-terminated. */
		uint16 Text[256];
		/** 0xAARRGGBB. */
		uint32 Color;
		/** Height in pixels of the game's 800x600 screen. */
		float Size;
	};

	/** A help prompt: the tooltip by the hand, or "Continue". */
	struct FBW1PromptRaw
	{
		uint16 Text[128];
		/** Where it is anchored, in the 800x600 screen: the hand, or its own spot. */
		float X;
		float Y;
		/** 0x02: at the hand. 0xF00: with four arrows. */
		uint32 Flags;
		/** 0 steady, 1 blinking, 2 blinking twice. */
		uint32 Mode;
		/** The mouse button its picture shows: 1 left, 2 right, 3 both, 4 middle. */
		uint32 Button;
		/** The row of mouse pictures, 3 for none. */
		uint32 Mouse;
		/** Picture size in pixels. */
		uint32 Icon;
		/** Text colour and picture tint, 0xAARRGGBB. */
		uint32 Color;
		uint32 Tint;
		/** Text goes left of the picture. */
		uint32 Left;
	};

	/** A ring round a player's influence, in Unreal space. */
	struct FBW1RingRaw
	{
		float Centre[3];
		float Radius;
		/** 0xAARRGGBB. */
		uint32 Color;
	};

	/** What the game shows over its picture, in its 800x600 screen. */
	struct FBW1HudRaw
	{
		/** The cinematic bars, 0 to 1. */
		float Bars;
		int32 TextBox[4];
		/** Newest (top) first. */
		uint32 LineCount;
		FBW1LineRaw Lines[4];
		uint32 PromptCount;
		FBW1PromptRaw Prompts[4];
		uint32 RingCount;
		FBW1RingRaw Rings[4];
		/** Balls of fire (the intro's meteor), in Unreal space. */
		uint32 GlowCount;
		float Glows[4][3];
	};

	/** The game's time of day. */
	struct FBW1SkyRaw
	{
		/** Hour of the day, 0 to 24. */
		float Hour;
		/** Hours from midnight, on either side of it: night until, dusk from, dusk until, full day from. */
		float Night;
		float DuskStart;
		float DuskEnd;
		float Day;
		/** How much of the moon is lit, 0 to 1. */
		float Moon;
		/** The hue of the game's sky and of its light now, against theirs by day: reddened at sunset, for one. */
		float SkyTint[3] = { 1.f, 1.f, 1.f };
		float LightTint[3] = { 1.f, 1.f, 1.f };
	};

	/** A patch of mist lying on the ground. */
	struct FBW1MistRaw
	{
		uint32 Id;
		/** Its middle, on the ground. */
		float Origin[3];
		float RadiusCm;
		/** How tall it is, as a multiple of what a patch that wide usually is. */
		float Height;
		/** Red, green, blue and opacity, 0 to 1. */
		float Color[4];
	};

	/** What the game's camera did in its last frame, once it can be driven. Poses are in Unreal space. */
	struct FBW1CameraLinkRaw
	{
		/** How many frames the game has set its camera in, and the last of them: the status is of that frame if its Frame is the same. */
		uint64 Serial;
		uint64 Frame;
		/** The camera that frame started from, and where the game's own camera code wanted it then. */
		float FromEye[3];
		float FromFocus[3];
		float WantedEye[3];
		float WantedFocus[3];
		/** The camera is the player's to move: no script, flight or fight has it. */
		uint32 Drivable;
		/** The sample (see FBW1Bridge::CameraDrive) the frame was drawn with, or 0 if with the game's own camera. */
		uint32 Applied;
		/** The camera moves the game allows the player: 1 pitch, 2 turn, 4 zoom, 8 drag the land, 0x20 the middle button. */
		uint32 Features;
		/** What the hand is doing to the game's camera (3: it holds the land), and the buttons the camera sees held. */
		uint32 Hand;
		uint32 Buttons;
		uint32 Reserved;
	};

	struct FBW1StatusRaw
	{
		uint64 Frame;
		double VirtualSeconds;
		double Speed;
		uint32 EntityCount;
		uint32 InGame;
		FBW1CameraRaw Camera;
		FBW1SkyRaw Sky;
		uint32 MistCount;
		/** The player's hand: its mesh index (for its texture), and how many vertices and indices Hand gives (none if not drawn). */
		int32 HandMesh;
		uint32 HandVertexCount;
		uint32 HandIndexCount;
		/** Changes only when the hand's triangles do. */
		uint32 HandTopology;
		/** How many animated objects Posed gives. */
		uint32 PosedCount;
		/** Set once the game's camera can be driven (see FBW1Bridge::CameraDrive). */
		uint32 Linked;
		FBW1CameraLinkRaw Link;
		/**
		 * Set when the game put the hand under its mouse: HandAt is then the point of
		 * the hand that is on the mouse's line of sight from Camera, HandMouse where
		 * that mouse was (0 to 1 across and down the game's picture), and HandState
		 * the state the hand is in (1: free). HandHeld is the entity drawn in it, or 0.
		 */
		uint32 HandPlaced;
		uint32 HandState;
		float HandAt[3];
		uint32 HandHeld;
		float HandMouse[2];
		/** How far straight up from that line of sight the hand is: one that holds something is held up. */
		float HandLift;
		/**
		 * The game has put the cursor somewhere itself CursorSets times since it was
		 * first seen (0: never), the last time at CursorAt (0 to 1 across and down
		 * its picture). See FBW1Bridge::CursorFollowed.
		 */
		float CursorAt[2];
		uint64 CursorSets;
	};
}

enum class EBW1Poll
{
	Running,
	/** The game quit by itself (its own Quit menu). */
	Exited,
	/** The bridge thread failed; see GetError. */
	Failed,
};

/** One running game. Not thread safe: use from the game thread. */
class BW1_API FBW1Bridge
{
public:
	~FBW1Bridge();

	/** Load the library and start the game described by the JSON config. */
	static TUniquePtr<FBW1Bridge> Start(const FString& LibraryPath, const FString& ConfigJson, FString& OutError);

	/** Fetch the newest snapshot. */
	EBW1Poll Poll(FBW1StatusRaw& OutStatus, TConstArrayView<FBW1EntityRaw>& OutEntities, TConstArrayView<FBW1MistRaw>& OutMists);
	FString GetError() const;
	/** The player's hand as of the last Poll: its vertices, and its triangles wound for Unreal. */
	void Hand(const FBW1StatusRaw& Status, TConstArrayView<FBW1HandVertexRaw>& OutVertices, TConstArrayView<uint32>& OutIndices) const;
	/** What the game shows over its picture, as of the last Poll. */
	void Hud(FBW1HudRaw& Out) const;
	/** The animated objects as of the last Poll, valid until the next. */
	void Posed(const FBW1StatusRaw& Status, TArray<FBW1PosedRaw>& Out) const;

	void MouseMove(float U, float V, float Aspect);
	void MouseButton(uint32 Button, bool bDown);
	void Wheel(int32 Delta);
	void Key(uint32 VirtualKey, bool bDown);

	/**
	 * Give the game this camera from its next frame on, until the next call or
	 * CameraRelease. It goes in order with the mouse and keys sent before and after
	 * it, and nothing waits for the game: a game frame takes the last pose sent
	 * before it, and its FBW1CameraLinkRaw::Applied then names it by Sample (not 0).
	 * The first call of either makes FBW1StatusRaw::Link be filled in, and the
	 * entities be all those round the camera rather than those the game had in view.
	 */
	void CameraDrive(const FVector& Eye, const FVector& Focus, uint32 Sample);
	/** Leave the game's camera to the game again. */
	void CameraRelease();
	/**
	 * Say that the mouse positions sent from now on are of a mouse that has gone
	 * where the game put its cursor the Sets-th time (FBW1StatusRaw::CursorSets; 0
	 * before it has put it anywhere). From the first call on, positions sent before
	 * we have followed the game's latest move do not reach the game, where they
	 * would move its cursor back.
	 */
	void CursorFollowed(uint64 Sets);

	/** Capture the game's own frames (needed only while they are shown). */
	void SetOriginal(bool bOn);
	/** Stop the guest after its next frame, or let it run again. */
	void SetHold(bool bOn);
	/** The guest is stopped: Poll and Frame give the same guest frame. */
	bool IsHeld() const;
	/** Save a Drydock checkpoint to Path before the guest runs further; while held, of the held frame. */
	void Checkpoint(const FString& Path);
	/** 1 while that checkpoint is being written, -1 if it failed (OutError says why), else 0. */
	int32 CheckpointState(FString& OutError) const;
	/** The game's newest own frame (RGBA8, valid until the next call), or null. */
	const uint8* Frame(uint32& OutWidth, uint32& OutHeight, uint64& OutSerial);

private:
	FBW1Bridge() = default;

	void* Library = nullptr;
	void* Handle = nullptr;

	void* (*StartFn)(const char*) = nullptr;
	void (*StopFn)(void*) = nullptr;
	const char* (*LastErrorFn)() = nullptr;
	int32 (*PollFn)(void*, FBW1StatusRaw*) = nullptr;
	const FBW1EntityRaw* (*EntitiesFn)(void*) = nullptr;
	const FBW1MistRaw* (*MistsFn)(void*) = nullptr;
	const FBW1HandVertexRaw* (*HandVerticesFn)(void*) = nullptr;
	const uint32* (*HandIndicesFn)(void*) = nullptr;
	int32 (*PosedFn)(void*, uint32, FBW1PosedRaw*) = nullptr;
	void (*HudFn)(void*, FBW1HudRaw*) = nullptr;
	void (*MouseMoveFn)(void*, float, float, float) = nullptr;
	void (*MouseButtonFn)(void*, uint32, int32) = nullptr;
	void (*WheelFn)(void*, int32) = nullptr;
	void (*KeyFn)(void*, uint32, int32) = nullptr;
	void (*CameraDriveFn)(void*, const float*, const float*, uint32) = nullptr;
	void (*CameraReleaseFn)(void*) = nullptr;
	void (*CursorFollowedFn)(void*, uint64) = nullptr;
	void (*SetOriginalFn)(void*, int32) = nullptr;
	const uint8* (*FrameFn)(void*, uint32*, uint32*, uint64*) = nullptr;
	void (*SetHoldFn)(void*, int32) = nullptr;
	int32 (*HeldFn)(void*) = nullptr;
	void (*CheckpointFn)(void*, const char*) = nullptr;
	int32 (*CheckpointStateFn)(void*) = nullptr;
};

/** Windows virtual-key code for an Unreal key, or 0 if the game has no equivalent. */
BW1_API uint32 BW1VirtualKeyFor(const FKey& Key);
