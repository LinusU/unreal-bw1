// Mirrors the running Black & White game: drives the view from the game camera and
// draws every object the game draws with its imported Nanite mesh.
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "BW1Bridge.h"
#include "BW1Posed.h"
#include "BW1Hud.h"
#include "BW1NativeCamera.h"
#include "BW1World.generated.h"

class ABW1Effect;
class ABW1Sky;
class UStaticMeshComponent;
class UCameraComponent;
class UInstancedStaticMeshComponent;
class UMaterialInterface;
class UStaticMesh;
class UTexture2D;
class UCanvas;
class UDynamicMeshComponent;

/** One tree of a forest, where it stands in the forest mesh's own space. */
USTRUCT()
struct FBW1ForestTree
{
	GENERATED_BODY()

	/** Index of the tree's mesh. */
	UPROPERTY()
	int32 Mesh = 0;

	UPROPERTY()
	FVector2f At = FVector2f::ZeroVector;

	/** About its trunk, in degrees. */
	UPROPERTY()
	float Turn = 0.f;

	UPROPERTY()
	float Scale = 1.f;
};

USTRUCT()
struct FBW1Forest
{
	GENERATED_BODY()

	UPROPERTY()
	TArray<FBW1ForestTree> Trees;
};

UCLASS(Config = Game)
class BW1_API ABW1World : public AActor
{
	GENERATED_BODY()

public:
	ABW1World();

	/** The Rust bridge library; relative paths are relative to the project directory. */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White")
	FString BridgeLibrary = TEXT("../../target/release/libbw1_bridge.dylib");

	/** Bridge config JSON (see game/config.example.json); relative to the project directory. */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White")
	FString BridgeConfig = TEXT("../../local/bw1.json");

	/** Imported mesh for each index of AllMeshes.g3d (filled by the BW1Import commandlet). */
	UPROPERTY(EditAnywhere, Category = "Black & White")
	TArray<TObjectPtr<UStaticMesh>> Meshes;

	/**
	 * The trees that stand for each forest mesh, by its index (planted by the
	 * BW1Import commandlet). The game draws a forest as sheets of canopy; with
	 * trees to draw instead, the sheets are left out.
	 */
	UPROPERTY(VisibleAnywhere, Category = "Black & White")
	TMap<int32, FBW1Forest> Forests;

	/** The steepest ground a forest's tree stands on, in degrees: beyond it is a rock face. */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White")
	float ForestSteepest = 55.f;

	/** Stand-in for objects whose mesh is not in AllMeshes.g3d (creatures, the hand, …). */
	UPROPERTY(EditAnywhere, Category = "Black & White")
	TObjectPtr<UStaticMesh> FallbackMesh;

	/**
	 * Object materials that follow the terrain, for opaque, masked, translucent and
	 * additive blending (made by the BW1Import commandlet).
	 */
	UPROPERTY(EditAnywhere, Category = "Black & White")
	TArray<TObjectPtr<UMaterialInterface>> MorphMaterials;

	UPROPERTY(VisibleAnywhere, Category = "Black & White")
	TObjectPtr<UCameraComponent> Camera;

	/** Height of the sea surface in cm (set by the BW1Import commandlet). */
	UPROPERTY(EditAnywhere, Category = "Black & White")
	float SeaLevel = 0.f;

	/**
	 * How far above the sea the camera stays, in cm. The game's own water sits lower
	 * than ours, so its camera can skim under our surface, where the sea vanishes.
	 */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White")
	float CameraAboveSea = 120.f;

	/** Forward mouse and keyboard to the game. */
	UPROPERTY(EditAnywhere, Category = "Black & White")
	bool bForwardInput = true;

	/** Show frame, speed and entity counts on screen. */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White")
	bool bShowStats = true;

	/**
	 * Frame rate cap. The emulated game shares the CPU with us; uncapped, Unreal's
	 * threads slowed it to under half speed. 0 leaves the engine's setting alone.
	 */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White")
	float MaxFPS = 60.f;

	/**
	 * Show the original game's own frames instead of our render (toggled with Tab).
	 * On at start, so menus, loading and saving work before our renderer has anything
	 * to draw.
	 */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White")
	bool bShowOriginal = true;

	/** Where Cmd+P writes comparisons; relative to the project directory. */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White")
	FString CompareDirectory = TEXT("../../local/compare");

	/**
	 * The picture's exposure by day, in stops. It does not adapt to the view, which
	 * brightened the game's dark, saturated land until it washed out: only the sky's
	 * time of day moves it (see ABW1Sky, which also holds the sun's and sky's light).
	 */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Light")
	float Exposure = -0.6f;

	/** How thick the game's mists are drawn, 1 being as meant. */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Light")
	float MistDensity = 1.f;

	/** Colour saturation, 1 being unchanged. */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Light")
	float Saturation = 1.f;

	/** The world currently receiving input (one per game world). */
	static ABW1World* Active;

	/** Called by UBW1ViewportClient for keys and mouse buttons; returns whether handled. */
	bool HandleKey(const FKey& Key, EInputEvent Event);

	/** Called by UBW1ViewportClient after the world is drawn: draws the original frame. */
	void DrawOverlay(UCanvas* Canvas);

	/** The part of a viewport of this size that shows the game: its aspect, centred. */
	FBox2D GameRect(FIntPoint ViewportSize) const;

protected:
	virtual void BeginPlay() override;
	virtual void EndPlay(const EEndPlayReason::Type Reason) override;
	virtual void Tick(float DeltaSeconds) override;

private:
	/**
	 * A comparison holds the game after a frame, renders that frame with our renderer
	 * until the lighting has settled, and saves both.
	 */
	enum class ECompare
	{
		Idle,
		AwaitingHold,
		Settling,
		AwaitingScreenshot,
	};

	/**
	 * `-BW1Replay=<comparison dir>`: draw what its info.json recorded, without the
	 * game, save replay.png there, then quit. For checking renderer changes.
	 * `-BW1Restore=<comparison dir>` instead runs the game on from that moment, from
	 * the checkpoint.ddck saved with it. `-BW1Capture=<seconds>` saves a comparison
	 * that long after the game is first in a land, as Cmd+P would, then quits.
	 */
	bool LoadReplay(const FString& Dir);
	void TickReplay();

	void StartCompare();
	void TickCompare();
	void SaveCompare(int32 Width, int32 Height, const TArray<FColor>& Rendered);
	void FinishCompare(const FString& Message);
	void ApplyCamera(const FBW1CameraRaw& Cam, float Alpha);
	/** Set the picture's exposure and saturation for the sky's time of day. */
	void ApplyLight();
	void ApplyEntities(TConstArrayView<FBW1EntityRaw> Entities);
	/** Spawn, move and remove the glows that belong to some of these entities. */
	void ApplyEffects(TConstArrayView<FBW1EntityRaw> Entities);
	void ClearEffects();
	/** Put a ball of mist where the game has each of these, and take away the rest. */
	void ApplyMists(TConstArrayView<FBW1MistRaw> Patches);
	/**
	 * Take the hand as the game posed it in a new frame: none if it draws none. The
	 * hand then moves there from where it is shown now, over the same time as the
	 * camera (see PoseHand).
	 */
	void ApplyHand(int32 Mesh, uint32 Topology, TConstArrayView<FBW1HandVertexRaw> Vertices, TConstArrayView<uint32> Indices);
	/** Show the hand Alpha of the way from where it was to where the game has it now. */
	void PoseHand(float Alpha);
	/**
	 * -BW1NativeCamera: the point of the hand that the game put on its mouse's line
	 * of sight in Status' frame, turned and sized as the hand was there, if the game
	 * put the hand under its mouse at all (see FHandPlace).
	 */
	TOptional<FTransform> HandAnchor() const;
	/** How large the game draws its hand this far (cm) from the camera (CHand::SetDistanceFromView). */
	static double HandScale(double Distance);
	/** Put the hand, and what it holds, under the cursor in the picture as it is shown now. */
	void PlaceHand(float Alpha);
	/**
	 * The game moves its cursor itself at times (back to where the middle button
	 * went down, when that is let go after turning the camera). On Windows the
	 * mouse goes on from there: move ours there too.
	 */
	void FollowCursor();
	/** Put the mouse at this place in the game's picture (0 to 1), if it is ours to move. */
	void MoveCursor(const FVector2D& At);
	/** Take the animated objects as the game posed them in a new frame, and drop the rest. */
	void ApplyPosed(TConstArrayView<FBW1PosedRaw> Objects);
	/** Show the animated objects Alpha of the way to their pose in the game's last frame. */
	void PosePosed(float Alpha);
	void ForwardMouse();
	/** The cursor in the game's picture, 0 to 1 from its top left, if the mouse is over the window. */
	TOptional<FVector2D> GameCursor() const;
	/**
	 * -BW1NativeCamera: move the player's camera here, every frame we draw, and give
	 * the game each pose (see FBW1NativeCamera). Called once the game's camera is
	 * shown, Alpha of the way to its newest, which stays shown while the game has
	 * the camera.
	 */
	void TickNativeCamera(float DeltaSeconds, float Alpha);
	/**
	 * -BW1CameraBench: once in a land, turn the wheel, drag with each button and
	 * hold a key, by the clock, and write what the camera shown did in every frame
	 * to local/camera-bench/<native|game>.csv, then quit. For measuring how fast
	 * the camera answers.
	 */
	void TickCameraBench(bool bRecord);
	/** Where a ray first meets the land or the sea, if it does. */
	bool TraceLand(const FVector& From, const FVector& Direction, FVector& OutHit) const;
	/** The height of the land, or of the sea where that is higher. */
	double LandHeight(double X, double Y) const;
	void SetShowOriginal(bool bOn);
	void ShapeWindow();
	void UpdateOriginalTexture();
	UInstancedStaticMeshComponent* ComponentFor(int32 Key);
	void DrapeOverTerrain(UInstancedStaticMeshComponent* Component);

	/** A forest's trees where they stand on the ground. */
	struct FPlantedForest
	{
		/** Where the forest was when its trees were stood up. */
		FTransform Forest;
		/** Mesh index and place of each tree that found ground to stand on. */
		TArray<TPair<int32, FTransform>> Trees;
		/** The land could be asked for its height. */
		bool bGrounded = false;
	};
	/** Stand a forest's trees on the ground, or recall where they stand. */
	const FPlantedForest& Plant(const FBW1EntityRaw& Entity, const FTransform& Transform, const FBW1Forest& Forest);
	/** By entity id. */
	TMap<uint32, FPlantedForest> Planted;

	TUniquePtr<FBW1Bridge> Bridge;
	/** The map's sky, which shows the game's time of day. */
	UPROPERTY(Transient)
	TObjectPtr<ABW1Sky> Sky;
	TMap<int32, TObjectPtr<UInstancedStaticMeshComponent>> MeshComponents;
	/**
	 * Objects drawn apart from the rest of their mesh's, by entity id: buildings being
	 * built (and their scaffolding), cut off at the height reached, and objects in a
	 * colour of their own.
	 */
	UPROPERTY(Transient)
	TMap<uint32, TObjectPtr<UStaticMeshComponent>> ApartComponents;
	/** Draw one, cut off Cut of the way up its mesh, in Colour if that is not transparent. */
	void ApplyApart(uint32 Id, int32 Mesh, const FTransform& Transform, float Cut, const FLinearColor& Colour);
	/** By entity id. */
	UPROPERTY(Transient)
	TMap<uint32, TObjectPtr<ABW1Effect>> Effects;

	/** By the game's id: the ball each mist is drawn in, and what it was last given. */
	UPROPERTY(Transient)
	TMap<uint32, TObjectPtr<UStaticMeshComponent>> Mists;
	TMap<uint32, FBW1MistRaw> MistsShown;

	/** The player's hand, skinned by the bridge. */
	FBW1PosedMesh Hand;
	/** Animated objects, skinned by the bridge, by entity id. */
	TMap<uint32, FBW1PosedMesh> Posed;
	/** Subtitles, prompts and bars over the picture, and the game's pictures it draws. */
	FBW1Hud Hud;
	UPROPERTY(Transient)
	TArray<TObjectPtr<UTexture2D>> HudTextures;
	/** Whether the engine showed its messages before a comparison's screenshot hid them. */
	bool bCompareScreenMessages = true;

	uint64 LastFrame = 0;
	FBW1CameraRaw PrevCamera = {};
	FBW1CameraRaw NextCamera = {};
	double CameraBlendStart = 0.0;
	double CameraBlendDuration = 1.0 / 30.0;
	FVector2D LastMouse = FVector2D(-1.0, -1.0);
	bool bNativeCamera = false;
	FBW1NativeCamera NativeCamera;
	/** The game is being given our camera poses. */
	bool bDrivingCamera = false;
	/** The game shows, by the hand, that the left button takes hold of the land there. */
	bool bLandUnderHand = false;
	/**
	 * The game puts its hand on the line of sight through its mouse, with the mouse
	 * and the camera of the same frame, at a distance that it eases, turned to
	 * point along that line and sized by that distance. We do the same in every
	 * frame we draw, with the cursor and the camera as they are shown then, so the
	 * hand is under the cursor at once. Its distance, its tilt and its fingers
	 * are the game's: the hand is drawn as the game posed it about its point on
	 * that line. The game puts its own hand where ours was as soon as it has the
	 * same mouse and camera, which is where a click finds it.
	 */
	struct FHandPlace
	{
		/** The hand's point in the game's last frame, if the game put it under its mouse. */
		TOptional<FTransform> Anchor;
		/**
		 * How far from the camera along the mouse's line of sight it was (cm), as shown
		 * when that frame came and in it, and how far straight up from there: a hand
		 * that holds something is held up.
		 */
		double DistanceFrom = 0.0;
		double DistanceTo = 0.0;
		double Lift = 0.0;
		/** The mouse it was under then, as the cursor is given (see GameCursor). */
		FVector2D Mouse = FVector2D::ZeroVector;
		/** The state of the game's hand (1: free). */
		uint32 State = 0;
		/** Where that point is shown now, how far from the camera, and the cursor it is under. */
		FTransform Shown = FTransform::Identity;
		double Distance = 0.0;
		FVector2D Cursor = FVector2D(0.5, 0.5);
		/** The entity the hand holds (0: none), and where it is about the hand's point if it is not animated. */
		uint32 Held = 0;
		TOptional<FTransform> HeldAbout;
		/**
		 * While the middle button turns the camera the game's hand stays where the
		 * button went down, whatever the mouse does, and when it is let go the game
		 * puts its cursor back there (see FollowCursor): where that is, and since when.
		 */
		TOptional<FVector2D> Pinned;
		double PinnedAt = 0.0;
	};
	FHandPlace HandPlace;
	/** The last move of the game's own of its cursor that ours has followed, once it follows them. */
	TOptional<uint64> CursorSetsFollowed;
	/** Where we put the mouse because the game was about to put its cursor there, and when. */
	TOptional<FVector2D> CursorForeseen;
	double CursorForeseenAt = 0.0;

	bool bCameraBench = false;
	/** When the bench began, its step, the cursor it holds, and what it has seen. */
	double BenchStart = 0.0;
	int32 BenchStep = 0;
	bool bBenchHand = false;
	/** How many of its pictures of the hand the bench has asked for. */
	int32 BenchPictures = 0;
	/** The game put the cursor back where the bench's sweep began, during the sweep that began then. */
	double BenchCursorBack = -1.0;
	/** The hand's point as the bench saw it shown, between which of the game's frames, and of which. */
	FVector BenchHandFrom = FVector::ZeroVector;
	FVector BenchHandTo = FVector::ZeroVector;
	FVector BenchHandShown = FVector::ZeroVector;
	uint64 BenchHandFrame = 0;
	TOptional<FVector2D> BenchCursor;
	TArray<FString> BenchRows;
	FString BenchEvent;
	FString Error;
	FBW1StatusRaw Status = {};
	/** The game's screen aspect (width / height). */
	float GameAspect = 4.f / 3.f;
	bool bWindowShaped = false;
	UPROPERTY(Transient)
	TObjectPtr<UTexture2D> OriginalTexture;
	uint64 OriginalSerial = 0;

	FString ReplayDir;
	int32 ReplayFramesLeft = 0;
	int32 ReplayFramesHeld = 0;

	ECompare Compare = ECompare::Idle;
	/** Where the comparison in progress is saved, named for when the game was held. */
	FString CompareDir;
	/** The game checkpoint for the last comparison is still being written. */
	bool bCompareCheckpointPending = false;
	/** -BW1Capture: seconds in a land before the comparison, or negative for none. */
	double CaptureAfter = -1.0;
	/** When the game was first seen in a land, for -BW1Capture. */
	double CaptureClock = 0.0;
	bool bQuitAfterCompare = false;
	/** Rendered frames left before the screenshot. */
	int32 CompareFramesLeft = 0;
	double CompareDeadline = 0.0;
	bool bCompareFromOriginal = false;
	/** Cursor in the game picture (0..1) when the comparison was asked for. */
	FVector2D CompareCursor = FVector2D(-1.0, -1.0);
	TArray<FBW1EntityRaw> CompareEntities;
	TArray<FBW1MistRaw> CompareMists;
	int32 CompareHandMesh = INDEX_NONE;
	TArray<FBW1HandVertexRaw> CompareHandVertices;
	TArray<uint32> CompareHandIndices;
	FDelegateHandle ScreenshotHandle;
};
