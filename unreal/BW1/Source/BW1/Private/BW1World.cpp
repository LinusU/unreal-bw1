#include "BW1World.h"

#include "BW1Effect.h"
#include "BW1Sky.h"

#include "HAL/IConsoleManager.h"
#include "Kismet/KismetSystemLibrary.h"

#include "Camera/CameraComponent.h"
#include "ContentStreaming.h"
#if WITH_EDITOR
#include "ShaderCompiler.h"
#include "TextureCompiler.h"
#endif
#include "Components/DynamicMeshComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "DynamicMesh/DynamicMesh3.h"
#include "DynamicMesh/DynamicMeshAttributeSet.h"
#include "EngineUtils.h"
#include "LandscapeProxy.h"
#include "EngineUtils.h"
#include "Dom/JsonObject.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "Engine/Canvas.h"
#include "Kismet/GameplayStatics.h"
#include "Engine/Engine.h"
#include "Engine/Texture2D.h"
#include "Engine/GameViewportClient.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "HAL/FileManager.h"
#include "ImageUtils.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "UnrealClient.h"
#include "GameFramework/PlayerController.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Widgets/SWindow.h"

DEFINE_LOG_CATEGORY_STATIC(LogBW1, Log, All);

/** Component key bit for instances draped over the terrain; the rest is the mesh index. */
static constexpr int32 MorphKey = 1 << 16;

ABW1World* ABW1World::Active = nullptr;

ABW1World::ABW1World()
{
	PrimaryActorTick.bCanEverTick = true;
	PrimaryActorTick.TickGroup = TG_PrePhysics;
	RootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));
	Camera = CreateDefaultSubobject<UCameraComponent>(TEXT("Camera"));
	Camera->SetupAttachment(RootComponent);
	// The game draws 4:3 and its mouse coordinates are in that frame, so match it
	// (letterboxed) rather than showing more than the game sees.
	Camera->bConstrainAspectRatio = true;
	Camera->SetAspectRatio(4.f / 3.f);
	Camera->SetFieldOfView(70.0f);
	// What is drawn over the world (see FBW1PosedMesh::SetOnTop) is pulled this far
	// towards the eye, so no ground comes in front of it, and looks the same.
	Camera->SetEnableFirstPersonScale(true);
	Camera->SetFirstPersonScale(0.05f);
}

static FString ResolveProjectPath(const FString& Path)
{
	return FPaths::IsRelative(Path) ? FPaths::ConvertRelativePathToFull(FPaths::ProjectDir(), Path) : Path;
}

void ABW1World::BeginPlay()
{
	Super::BeginPlay();
	Active = this;
	for (TActorIterator<ABW1Sky> It(GetWorld()); It; ++It)
	{
		Sky = *It;
	}
	if (!Sky)
	{
		UE_LOG(LogBW1, Warning, TEXT("This map has no sky: run the BW1Import commandlet again for the time of day"));
	}
	ApplyLight();
	if (MaxFPS > 0.f)
	{
		// Set by code, after the game user settings have applied their own limit.
		if (IConsoleVariable* Var = IConsoleManager::Get().FindConsoleVariable(TEXT("t.MaxFPS")))
		{
			Var->Set(MaxFPS, ECVF_SetByCode);
		}
	}

	if (APlayerController* PC = GetWorld()->GetFirstPlayerController())
	{
		PC->SetViewTarget(this);
		PC->bShowMouseCursor = true;
		// The game's hand is the pointer: keep the mouse free, but draw no cursor of its own.
		PC->DefaultMouseCursor = EMouseCursor::None;
		FInputModeGameAndUI Mode;
		Mode.SetHideCursorDuringCapture(false);
		Mode.SetLockMouseToViewportBehavior(EMouseLockMode::DoNotLock);
		PC->SetInputMode(Mode);
	}

	FString Replay;
	if (FParse::Value(FCommandLine::Get(), TEXT("BW1Replay="), Replay))
	{
		bShowStats = false;
		bShowOriginal = false;
		if (!LoadReplay(ResolveProjectPath(Replay)))
		{
			UE_LOG(LogBW1, Error, TEXT("Cannot replay %s"), *Replay);
			FPlatformMisc::RequestExit(false);
		}
		return;
	}

	FString ConfigJson;
	const FString ConfigPath = ResolveProjectPath(BridgeConfig);
	if (!FFileHelper::LoadFileToString(ConfigJson, *ConfigPath))
	{
		Error = FString::Printf(TEXT("Could not read bridge config %s (copy game/config.example.json to local/bw1.json)"), *ConfigPath);
		UE_LOG(LogBW1, Error, TEXT("%s"), *Error);
		return;
	}
	FString Restore;
	if (FParse::Value(FCommandLine::Get(), TEXT("BW1Restore="), Restore))
	{
		// A comparison folder (or just its name), or a checkpoint file itself.
		const FString Named = ResolveProjectPath(CompareDirectory) / Restore;
		Restore = IFileManager::Get().DirectoryExists(*Named) ? Named : ResolveProjectPath(Restore);
		if (IFileManager::Get().DirectoryExists(*Restore))
		{
			Restore /= TEXT("checkpoint.ddck");
		}
		TSharedPtr<FJsonObject> Config;
		if (!FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(ConfigJson), Config) || !Config)
		{
			Error = FString::Printf(TEXT("Bridge config %s is not JSON"), *ConfigPath);
			UE_LOG(LogBW1, Error, TEXT("%s"), *Error);
			return;
		}
		Restore = FPaths::ConvertRelativePathToFull(Restore);
		Config->SetStringField(TEXT("restore"), Restore);
		ConfigJson.Reset();
		FJsonSerializer::Serialize(Config.ToSharedRef(), TJsonWriterFactory<>::Create(&ConfigJson));
		UE_LOG(LogBW1, Display, TEXT("Starting the game from %s"), *Restore);
	}
	FParse::Value(FCommandLine::Get(), TEXT("BW1Capture="), CaptureAfter);
	{
		TSharedPtr<FJsonObject> Config;
		FString Root;
		if (FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(ConfigJson), Config) && Config && Config->TryGetStringField(TEXT("root"), Root))
		{
			Hud.Load(ResolveProjectPath(Root), HudTextures);
		}
	}
	Bridge = FBW1Bridge::Start(ResolveProjectPath(BridgeLibrary), ConfigJson, Error);
	if (!Bridge)
	{
		UE_LOG(LogBW1, Error, TEXT("%s"), *Error);
	}
	bNativeCamera = Bridge && FParse::Param(FCommandLine::Get(), TEXT("BW1NativeCamera"));
	bCameraBench = Bridge && FParse::Param(FCommandLine::Get(), TEXT("BW1CameraBench"));
	if (bNativeCamera)
	{
		NativeCamera.SeaLevel = SeaLevel;
		NativeCamera.AboveSea = CameraAboveSea;
		NativeCamera.Ground.Trace = [this](const FVector& From, const FVector& Direction, FVector& OutHit) { return TraceLand(From, Direction, OutHit); };
		NativeCamera.Ground.Height = [this](double X, double Y) { return LandHeight(X, Y); };
		// From here on the bridge says what the game's camera does.
		Bridge->CameraRelease();
		UE_LOG(LogBW1, Display, TEXT("The player's camera is moved here (-BW1NativeCamera)"));
	}
	// Starts on the game's own frames unless -BW1Modern; Tab switches either way.
	SetShowOriginal(bShowOriginal && !FParse::Param(FCommandLine::Get(), TEXT("BW1Modern")));
}

void ABW1World::ApplyLight()
{
	FPostProcessSettings& Post = Camera->PostProcessSettings;
	Post.bOverride_AutoExposureMethod = true;
	Post.AutoExposureMethod = AEM_Manual;
	Post.bOverride_AutoExposureApplyPhysicalCameraExposure = true;
	Post.AutoExposureApplyPhysicalCameraExposure = false;
	Post.bOverride_AutoExposureBias = true;
	Post.AutoExposureBias = Exposure + (Sky ? Sky->GetExposure() : 0.f);
	Post.bOverride_ColorSaturation = true;
	Post.ColorSaturation = FVector4(Saturation, Saturation, Saturation, 1.0);
}

void ABW1World::EndPlay(const EEndPlayReason::Type Reason)
{
	UGameViewportClient::OnScreenshotCaptured().Remove(ScreenshotHandle);
	Bridge.Reset();
	if (Active == this)
	{
		Active = nullptr;
	}
	Super::EndPlay(Reason);
}

void ABW1World::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (!bWindowShaped && GetWorld()->GetTimeSeconds() > 0.5)
	{
		bWindowShaped = true;
		ShapeWindow();
	}

	TickCameraBench(/*bRecord=*/false);
	if (Bridge)
	{
		TConstArrayView<FBW1EntityRaw> Entities;
		TConstArrayView<FBW1MistRaw> Patches;
		TConstArrayView<FBW1HandVertexRaw> HandVertices;
		TConstArrayView<uint32> HandIndices;
		TArray<FBW1PosedRaw> PosedObjects;
		// Asked before polling, so a held game's poll is of the held frame.
		const bool bHeld = Compare == ECompare::AwaitingHold && Bridge->IsHeld();
		const EBW1Poll Poll = Bridge->Poll(Status, Entities, Patches);
		if (Poll == EBW1Poll::Running)
		{
			Bridge->Hand(Status, HandVertices, HandIndices);
		}
		if (Poll == EBW1Poll::Exited)
		{
			// Quitting from the game's own menu quits the whole thing. Dropping the
			// bridge shuts Drydock down, which writes the overlay.
			UE_LOG(LogBW1, Display, TEXT("The game exited; quitting"));
			Bridge.Reset();
			UKismetSystemLibrary::QuitGame(this, nullptr, EQuitPreference::Quit, false);
			return;
		}
		if (Poll == EBW1Poll::Failed)
		{
			Error = Bridge->GetError();
			UE_LOG(LogBW1, Error, TEXT("Bridge stopped: %s"), *Error);
			Bridge.Reset();
		}
		else if (!Status.InGame)
		{
			// Another land may come next, with its temples and mists elsewhere.
			ClearEffects();
			ApplyMists({});
			HandPlace = FHandPlace();
			ApplyHand(INDEX_NONE, 0, {}, {});
			ApplyPosed({});
			Hud.Clear();
			Hud.SetHandShift(FVector2D::ZeroVector);
			NativeCamera.Reset();
			if (bDrivingCamera)
			{
				Bridge->CameraRelease();
				bDrivingCamera = false;
			}
		}
		else if (Status.Frame != LastFrame)
		{
			const double Now = FPlatformTime::Seconds();
			if (LastFrame != 0)
			{
				// Blend towards the new camera over about one guest frame interval.
				CameraBlendDuration = FMath::Clamp(Now - CameraBlendStart, 1.0 / 120.0, 0.25);
				const float Alpha = FMath::Clamp(float((Now - CameraBlendStart) / CameraBlendDuration), 0.f, 1.f);
				// Start from where we are now so blends chain without jumps.
				FBW1CameraRaw Current = PrevCamera;
				for (int32 i = 0; i < 3; ++i)
				{
					Current.Eye[i] = FMath::Lerp(PrevCamera.Eye[i], NextCamera.Eye[i], Alpha);
					Current.Focus[i] = FMath::Lerp(PrevCamera.Focus[i], NextCamera.Focus[i], Alpha);
				}
				Current.FovDeg = FMath::Lerp(PrevCamera.FovDeg, NextCamera.FovDeg, Alpha);
				PrevCamera = Current;
			}
			else
			{
				PrevCamera = Status.Camera;
			}
			NextCamera = Status.Camera;
			CameraBlendStart = Now;
			LastFrame = Status.Frame;
			// The hand goes on from where it is shown, if it was under the cursor.
			const bool bWasPlaced = HandPlace.Anchor.IsSet();
			HandPlace.Anchor = bNativeCamera && Compare == ECompare::Idle ? HandAnchor() : TOptional<FTransform>();
			HandPlace.DistanceTo = (FVector(Status.HandAt[0], Status.HandAt[1], Status.HandAt[2] - Status.HandLift) - FVector(Status.Camera.Eye[0], Status.Camera.Eye[1], Status.Camera.Eye[2])).Size();
			HandPlace.DistanceFrom = bWasPlaced ? HandPlace.Distance : HandPlace.DistanceTo;
			HandPlace.Lift = Status.HandLift;
			HandPlace.Mouse = FVector2D(Status.HandMouse[0], Status.HandMouse[1]);
			HandPlace.State = Status.HandState;
			HandPlace.Held = HandPlace.Anchor ? Status.HandHeld : 0;
			HandPlace.HeldAbout.Reset();
			ApplyEntities(Entities);
			ApplyMists(Patches);
			ApplyHand(Status.HandMesh, Status.HandTopology, HandVertices, HandIndices);
			Bridge->Posed(Status, PosedObjects);
			ApplyPosed(PosedObjects);
			FBW1HudRaw HudState;
			Bridge->Hud(HudState);
			Hud.Set(HudState);
			// The prompt by the hand that says the left button moves the land: the
			// left mouse button's picture with the four arrows.
			bLandUnderHand = false;
			for (uint32 i = 0; i < HudState.PromptCount; ++i)
			{
				const FBW1PromptRaw& Prompt = HudState.Prompts[i];
				bLandUnderHand |= (Prompt.Flags & 0xF02) == 0xF02 && Prompt.Button == 1;
			}
			if (Sky)
			{
				Sky->SetTime(Status.Sky, /*bAtOnce=*/false);
			}
		}
		if (bHeld && Poll == EBW1Poll::Running)
		{
			// Show exactly the held camera, not a blend towards it.
			PrevCamera = NextCamera = Status.Camera;
			CompareEntities = Entities;
			CompareMists = Patches;
			CompareHandMesh = Status.HandMesh;
			CompareHandVertices = HandVertices;
			CompareHandIndices = HandIndices;
			// Show the hand where it is in the held frame too.
			HandPlace.Anchor.Reset();
			ApplyHand(Status.HandMesh, Status.HandTopology, HandVertices, HandIndices);
			PoseHand(1.f);
			Hand.Settle();
			PosePosed(1.f);
			for (auto& [Id, Mesh] : Posed)
			{
				Mesh.Settle();
			}
			// The game as it is held, so this moment can be played on from later.
			CompareDir = ResolveProjectPath(CompareDirectory) / FDateTime::Now().ToString(TEXT("%Y%m%d-%H%M%S"));
			IFileManager::Get().MakeDirectory(*CompareDir, /*Tree=*/true);
			Bridge->Checkpoint(FPaths::ConvertRelativePathToFull(CompareDir / TEXT("checkpoint.ddck")));
			bCompareCheckpointPending = true;
			Compare = ECompare::Settling;
			// Lumen and streaming need longer if we were not rendering the world.
			CompareFramesLeft = bCompareFromOriginal ? 120 : 30;
		}
		if (LastFrame != 0)
		{
			const float Alpha = FMath::Clamp(float((FPlatformTime::Seconds() - CameraBlendStart) / CameraBlendDuration), 0.f, 1.f);
			ApplyCamera(NextCamera, Alpha);
			PoseHand(Alpha);
			PosePosed(Alpha);
			// A comparison shows the game's frame as the game drew it.
			if (bNativeCamera && Bridge && Status.InGame && Compare == ECompare::Idle)
			{
				TickNativeCamera(DeltaSeconds, Alpha);
			}
			if (Bridge && Status.InGame)
			{
				FollowCursor();
			}
			// Once the camera is as it will be drawn.
			PlaceHand(Alpha);
		}
		// Bridge may have just been reset above.
		if (Bridge && bShowOriginal)
		{
			UpdateOriginalTexture();
		}
		if (Bridge && bForwardInput)
		{
			ForwardMouse();
		}
	}
	if (CaptureAfter >= 0.0 && Bridge && Status.InGame && Compare == ECompare::Idle)
	{
		const double Now = FPlatformTime::Seconds();
		if (CaptureClock == 0.0)
		{
			CaptureClock = Now;
		}
		else if (Now - CaptureClock >= CaptureAfter)
		{
			CaptureAfter = -1.0;
			bQuitAfterCompare = true;
			StartCompare();
		}
	}
	TickCompare();
	TickReplay();
	TickCameraBench(/*bRecord=*/true);
	ApplyLight();

	// Kept out of comparison screenshots.
	if (GEngine && Compare == ECompare::Idle && (bShowStats || !Error.IsEmpty()))
	{
		const FString Text = !Error.IsEmpty()
			? FString::Printf(TEXT("Black & White bridge: %s"), *Error)
			: FString::Printf(TEXT("B&W frame %llu  t=%.1fs  speed %.2fx  objects %u  hour %.1f%s%s"), Status.Frame, Status.VirtualSeconds,
				Status.Speed, Status.EntityCount, Sky ? Sky->GetTime().Hour : Status.Sky.Hour, Status.InGame ? TEXT("") : TEXT("  (loading)"),
				!bNativeCamera ? TEXT("")
				: NativeCamera.GetAuthority() == FBW1NativeCamera::EAuthority::Native
					? *FString::Printf(TEXT("  camera ours (%.0f ms to the game)"), NativeCamera.GetSyncDelay() * 1000.0)
					: *FString::Printf(TEXT("  camera the game's: %s"), NativeCamera.GetReason()));
		GEngine->AddOnScreenDebugMessage(int32(GetUniqueID()), 0.f, Error.IsEmpty() ? FColor::White : FColor::Red, Text);
	}
}

void ABW1World::ApplyCamera(const FBW1CameraRaw& Cam, float Alpha)
{
	FVector Eye, Focus;
	for (int32 i = 0; i < 3; ++i)
	{
		Eye[i] = FMath::Lerp(PrevCamera.Eye[i], Cam.Eye[i], Alpha);
		Focus[i] = FMath::Lerp(PrevCamera.Focus[i], Cam.Focus[i], Alpha);
	}
	// Lift the camera out of the water, still looking at what the game looks at.
	Eye.Z = FMath::Max(Eye.Z, double(SeaLevel + CameraAboveSea));
	const FVector Dir = Focus - Eye;
	if (Dir.IsNearlyZero())
	{
		return;
	}
	// The game never rolls its camera: world up is always +Z here.
	Camera->SetWorldLocationAndRotation(Eye, Dir.Rotation());
	// Unreal's FOV is horizontal, like the game's.
	Camera->SetFieldOfView(FMath::Lerp(PrevCamera.FovDeg, Cam.FovDeg, Alpha));
}

UInstancedStaticMeshComponent* ABW1World::ComponentFor(int32 Key)
{
	if (TObjectPtr<UInstancedStaticMeshComponent>* Found = MeshComponents.Find(Key))
	{
		return *Found;
	}
	const int32 MeshIndex = Key < 0 ? Key : Key & ~MorphKey;
	UStaticMesh* Mesh = Meshes.IsValidIndex(MeshIndex) ? Meshes[MeshIndex].Get() : nullptr;
	if (!Mesh)
	{
		Mesh = FallbackMesh;
	}
	if (!Mesh)
	{
		MeshComponents.Add(Key, nullptr);
		return nullptr;
	}
	UInstancedStaticMeshComponent* C = NewObject<UInstancedStaticMeshComponent>(this, *FString::Printf(TEXT("Mesh_%d"), Key));
	C->SetStaticMesh(Mesh);
	C->SetMobility(EComponentMobility::Movable);
	C->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	C->SetupAttachment(RootComponent);
	if (Key >= 0 && (Key & MorphKey))
	{
		DrapeOverTerrain(C);
	}
	C->RegisterComponent();
	MeshComponents.Add(Key, C);
	return C;
}

void ABW1World::DrapeOverTerrain(UInstancedStaticMeshComponent* Component)
{
	// The offset can be far larger than the mesh itself.
	Component->BoundsScale = 3.f;
	for (int32 Slot = 0; Slot < Component->GetNumMaterials(); ++Slot)
	{
		UMaterialInterface* Material = Component->GetMaterial(Slot);
		if (!Material)
		{
			continue;
		}
		const EBlendMode Blend = Material->GetBlendMode();
		const int32 Kind = Blend == BLEND_Masked ? 1 : Blend == BLEND_Translucent ? 2 : Blend == BLEND_Additive ? 3 : 0;
		if (!MorphMaterials.IsValidIndex(Kind) || !MorphMaterials[Kind])
		{
			continue;
		}
		UMaterialInstanceDynamic* Draped = UMaterialInstanceDynamic::Create(MorphMaterials[Kind], Component);
		UTexture* Texture = nullptr;
		if (Material->GetTextureParameterValue(FHashedMaterialParameterInfo(TEXT("BaseTexture")), Texture) && Texture)
		{
			Draped->SetTextureParameterValue(TEXT("BaseTexture"), Texture);
		}
		FLinearColor Tint;
		if (Material->GetVectorParameterValue(FHashedMaterialParameterInfo(TEXT("Tint")), Tint))
		{
			Draped->SetVectorParameterValue(TEXT("Tint"), Tint);
		}
		Component->SetMaterial(Slot, Draped);
	}
}

void ABW1World::ApplyEffects(TConstArrayView<FBW1EntityRaw> Entities)
{
	TSet<uint32> Seen;
	for (const FBW1EntityRaw& E : Entities)
	{
		FVector Origin(E.Origin[0], E.Origin[1], E.Origin[2]);
		EBW1Effect Kind = EBW1Effect::Sparkle;
		FLinearColor Color;
		const UStaticMesh* Mesh = Meshes.IsValidIndex(E.Mesh) ? Meshes[E.Mesh].Get() : nullptr;
		// The game's quest scrolls (AllMeshes.h MSH_I_MINISCROLL_*), plain and active.
		if (E.Mesh == 315 || E.Mesh == 316)
		{
			Color = FLinearColor(1.f, 0.45f, 0.18f); // bronze
		}
		else if (E.Mesh == 317 || E.Mesh == 318)
		{
			Color = FLinearColor(1.f, 0.68f, 0.2f); // gold
		}
		else if (E.Mesh == 319 || E.Mesh == 320)
		{
			Color = FLinearColor(0.55f, 0.75f, 1.f); // silver
		}
		else if (Mesh && Mesh->GetName().Contains(TEXT("temple")) && !Mesh->GetName().Contains(TEXT("SCAFFOLD")))
		{
			// Only once it is built.
			if (E.Cut < 1.f)
			{
				TObjectPtr<ABW1Effect> Unbuilt;
				if (Effects.RemoveAndCopyValue(E.Id, Unbuilt) && Unbuilt)
				{
					Unbuilt->Destroy();
				}
				continue;
			}
			// The beam rises from the top of the temple. Every temple gets the first
			// player's red: the game's owner colour is not read yet.
			Kind = EBW1Effect::Beam;
			Color = FLinearColor(1.f, 0.07f, 0.05f);
			Origin.Z += Mesh->GetBoundingBox().Max.Z * 0.9;
		}
		else
		{
			continue;
		}
		Seen.Add(E.Id);
		TObjectPtr<ABW1Effect>& Effect = Effects.FindOrAdd(E.Id);
		if (!Effect)
		{
			Effect = GetWorld()->SpawnActor<ABW1Effect>(Origin, FRotator::ZeroRotator);
			Effect->Setup(Kind, Color);
		}
		Effect->SetActorLocation(Origin);
	}
	for (auto It = Effects.CreateIterator(); It; ++It)
	{
		// The game only lists what is in view, but a temple stays put and its beam
		// shows from far outside it.
		if (!Seen.Contains(It.Key()) && !(It.Value() && It.Value()->GetKind() == EBW1Effect::Beam))
		{
			if (It.Value())
			{
				It.Value()->Destroy();
			}
			It.RemoveCurrent();
		}
	}
}

void ABW1World::ClearEffects()
{
	for (auto& [Id, Effect] : Effects)
	{
		if (Effect)
		{
			Effect->Destroy();
		}
	}
	Effects.Empty();
}

void ABW1World::ApplyMists(TConstArrayView<FBW1MistRaw> Patches)
{
	const int32 Before = Mists.Num();
	// Made by the BW1Import commandlet.
	static const TCHAR* MaterialPath = TEXT("/Game/Imported/Materials/M_FxMist.M_FxMist");
	static const TCHAR* SpherePath = TEXT("/Engine/BasicShapes/Sphere.Sphere");
	// The game adds a mist's colour to the picture, so how bright the colour is counts
	// as much as its opacity: the dark ones are barely there. Most are a half-opaque
	// mid grey, which is 1 here.
	const auto Weight = [](const FBW1MistRaw& P) { return 4.f * P.Color[3] * FMath::Max3(P.Color[0], P.Color[1], P.Color[2]); };

	TSet<uint32> Seen;
	for (const FBW1MistRaw& P : Patches)
	{
		if (Weight(P) < 0.02f || P.RadiusCm < 1.f)
		{
			continue;
		}
		Seen.Add(P.Id);
		if (const FBW1MistRaw* Shown = MistsShown.Find(P.Id); Shown && FMemory::Memcmp(Shown, &P, sizeof(P)) == 0)
		{
			continue;
		}
		TObjectPtr<UStaticMeshComponent>& Ball = Mists.FindOrAdd(P.Id);
		if (!Ball)
		{
			UStaticMesh* Sphere = LoadObject<UStaticMesh>(nullptr, SpherePath);
			UMaterialInterface* Material = LoadObject<UMaterialInterface>(nullptr, MaterialPath);
			if (!Sphere || !Material)
			{
				UE_LOG(LogBW1, Warning, TEXT("No mist material: run the BW1Import commandlet again"));
				Mists.Remove(P.Id);
				return;
			}
			Ball = NewObject<UStaticMeshComponent>(this);
			Ball->SetupAttachment(RootComponent);
			Ball->SetMobility(EComponentMobility::Movable);
			Ball->SetStaticMesh(Sphere);
			Ball->SetCastShadow(false);
			Ball->SetCollisionEnabled(ECollisionEnabled::NoCollision);
			Ball->bVisibleInRayTracing = false;
			Ball->bAffectDynamicIndirectLighting = false;
			// The material looks through the ball from its far side, so that it still
			// draws with the camera inside.
			Ball->SetReverseCulling(true);
			Ball->SetMaterial(0, UMaterialInstanceDynamic::Create(Material, Ball));
			Ball->RegisterComponent();
		}
		MistsShown.Add(P.Id, P);
		const FVector Centre(P.Origin[0], P.Origin[1], P.Origin[2]);
		Ball->SetWorldLocation(Centre);
		// The engine's sphere is 100 cm across, and its flat faces cut inside that.
		Ball->SetWorldScale3D(FVector(P.RadiusCm * 2.1f / 100.f));
		// The game's mist is a dome as tall as it is wide. A layer nearer the ground
		// reads better as mist once it is lit and has depth.
		const float Tall = FMath::Clamp(P.RadiusCm * 0.3f, 400.f, 1500.f) * FMath::Max(P.Height, 0.1f);
		const float Brightest = FMath::Max3(P.Color[0], P.Color[1], P.Color[2]);
		// Its hue, and no more than a little of it: mist is lit, not painted.
		const FLinearColor Hue = FLinearColor::FromSRGBColor(FLinearColor(P.Color[0] / Brightest, P.Color[1] / Brightest, P.Color[2] / Brightest).ToFColor(false));
		UMaterialInstanceDynamic* Instance = CastChecked<UMaterialInstanceDynamic>(Ball->GetMaterial(0));
		Instance->SetVectorParameterValue(TEXT("Centre"), FLinearColor(float(Centre.X), float(Centre.Y), float(Centre.Z)));
		Instance->SetScalarParameterValue(TEXT("Radius"), P.RadiusCm);
		Instance->SetScalarParameterValue(TEXT("Tall"), Tall);
		Instance->SetScalarParameterValue(TEXT("Density"), 0.0003f * MistDensity * FMath::Min(Weight(P), 2.f));
		Instance->SetVectorParameterValue(TEXT("Tint"), FMath::Lerp(FLinearColor::White, Hue, 0.5f));
	}
	for (auto It = Mists.CreateIterator(); It; ++It)
	{
		if (!Seen.Contains(It.Key()))
		{
			if (It.Value())
			{
				It.Value()->DestroyComponent();
			}
			MistsShown.Remove(It.Key());
			It.RemoveCurrent();
		}
	}
	if (Mists.Num() != Before)
	{
		UE_LOG(LogBW1, Log, TEXT("Drawing %d of %d mists"), Mists.Num(), Patches.Num());
	}
}

void ABW1World::ApplyHand(int32 Mesh, uint32 Topology, TConstArrayView<FBW1HandVertexRaw> Vertices, TConstArrayView<uint32> Indices)
{
	const FTransform* Anchor = HandPlace.Anchor ? &*HandPlace.Anchor : nullptr;
	Hand.Apply(RootComponent, Mesh, Topology, Vertices, Indices, [this, Mesh]() -> UMaterialInterface*
	{
		// The hand's own material (made by the BW1Import commandlet), with its mesh's texture.
		static const TCHAR* SkinPath = TEXT("/Game/Imported/Materials/M_Hand.M_Hand");
		UStaticMesh* Source = Meshes.IsValidIndex(Mesh) ? Meshes[Mesh].Get() : nullptr;
		UMaterialInterface* Painted = Source ? Source->GetMaterial(0) : nullptr;
		UMaterialInterface* Skin = LoadObject<UMaterialInterface>(nullptr, SkinPath);
		UTexture* Texture = nullptr;
		if (Skin && Painted && Painted->GetTextureParameterValue(FHashedMaterialParameterInfo(TEXT("BaseTexture")), Texture) && Texture)
		{
			UMaterialInstanceDynamic* Instance = UMaterialInstanceDynamic::Create(Skin, this);
			Instance->SetTextureParameterValue(TEXT("BaseTexture"), Texture);
			return Instance;
		}
		UE_CLOG(!Skin, LogBW1, Warning, TEXT("No hand material: run the BW1Import commandlet again"));
		return Painted;
	}, Anchor);
}

void ABW1World::PoseHand(float Alpha)
{
	Hand.Pose(Alpha);
}

void ABW1World::FollowCursor()
{
	if (!CursorSetsFollowed)
	{
		// Whatever it did before we came, the mouse is ours from here.
		CursorSetsFollowed = Status.CursorSets;
		Bridge->CursorFollowed(Status.CursorSets);
		return;
	}
	if (Status.CursorSets == *CursorSetsFollowed)
	{
		return;
	}
	const FVector2D At(Status.CursorAt[0], Status.CursorAt[1]);
	UE_LOG(LogBW1, Verbose, TEXT("The game put its cursor at %.3f, %.3f"), At.X, At.Y);
	// Where we put ours already, when the middle button was let go: it has moved on
	// from there since, and what it sent the game meanwhile did not get there.
	if (CursorForeseen && FPlatformTime::Seconds() < CursorForeseenAt + 1.0 && At.Equals(*CursorForeseen, 0.004))
	{
		LastMouse = FVector2D(-1.0, -1.0);
	}
	else
	{
		MoveCursor(At);
	}
	CursorForeseen.Reset();
	CursorSetsFollowed = Status.CursorSets;
	Bridge->CursorFollowed(Status.CursorSets);
}

void ABW1World::MoveCursor(const FVector2D& At)
{
	UGameViewportClient* VC = GetWorld()->GetGameViewport();
	if (BenchCursor)
	{
		BenchCursorBack = FPlatformTime::Seconds() - BenchStart;
		BenchCursor = At;
	}
	// Only a mouse that is ours to move: over the picture, in a window in front.
	else if (VC && VC->Viewport && VC->Viewport->HasFocus() && GameCursor())
	{
		const FBox2D Rect = GameRect(VC->Viewport->GetSizeXY());
		const FVector2D Pixel = Rect.Min + At * Rect.GetSize();
		VC->Viewport->SetMouse(FMath::RoundToInt32(Pixel.X), FMath::RoundToInt32(Pixel.Y));
	}
	else
	{
		return;
	}
	HandPlace.Cursor = At;
	// The game has it there already: nothing to tell it until the mouse moves on.
	LastMouse = At;
}

TOptional<FTransform> ABW1World::HandAnchor() const
{
	if (!Status.HandPlaced || Status.HandVertexCount == 0)
	{
		return {};
	}
	const FVector At(Status.HandAt[0], Status.HandAt[1], Status.HandAt[2]);
	const FVector Sight = At - FVector(Status.Camera.Eye[0], Status.Camera.Eye[1], Status.Camera.Eye[2]);
	// It points the way the line of sight goes over the ground, upright.
	return FTransform(FRotator(0.0, FMath::RadiansToDegrees(FMath::Atan2(Sight.Y, Sight.X)), 0.0), At, FVector(HandScale(Sight.Size())));
}

double ABW1World::HandScale(double Distance)
{
	// In the game's metres: nearer than 10 it shrinks, further than 150 it grows,
	// though less than it would need to stay as large in the picture.
	constexpr double Nearest = 2.0, Near = 10.0, Far = 150.0, Furthest = 1800.0;
	const double D = FMath::Clamp(Distance / 100.0, Nearest, Furthest);
	double Scale = D < Near ? FMath::Pow(D / Near, 0.8) : 1.0;
	if (D > Far)
	{
		Scale *= (1.0 - 0.3 * (D - Far) / (Furthest - Far)) * (D / Far);
	}
	return Scale;
}

void ABW1World::PlaceHand(float Alpha)
{
	if (!HandPlace.Anchor || !Hand.IsAnchored())
	{
		Hud.SetHandShift(FVector2D::ZeroVector);
		return;
	}
	// The game's hand has moved with its mouse though the middle button is down, in
	// a frame from well after it went down: nothing holds it.
	if (HandPlace.Pinned && CameraBlendStart > HandPlace.PinnedAt + 0.25 && !HandPlace.Mouse.Equals(*HandPlace.Pinned, 0.004))
	{
		HandPlace.Pinned.Reset();
	}
	if (HandPlace.Pinned)
	{
		HandPlace.Cursor = *HandPlace.Pinned;
	}
	// Where the mouse was last over the picture: the game's stays there too.
	else if (const TOptional<FVector2D> Cursor = GameCursor())
	{
		HandPlace.Cursor = *Cursor;
	}
	const FVector Eye = Camera->GetComponentLocation();
	const FBW1Pose View{ Eye, Eye + Camera->GetForwardVector() * 100.0 };
	const FVector Sight = FBW1NativeCamera::CursorRay(View, HandPlace.Cursor, Camera->FieldOfView, GameAspect);
	double Distance = FMath::Lerp(HandPlace.DistanceFrom, HandPlace.DistanceTo, double(Alpha));
	// The game lets a free hand sink to the land slowly, but lifts it at once to
	// stay as far above the land as it is large (3.2 m at its usual size).
	FVector Land;
	if (HandPlace.State == 1 && TraceLand(Eye, Sight, Land) && Land.Z > SeaLevel + 10.0)
	{
		constexpr double Above = 320.0;
		Distance = FMath::Min(Distance, (Land - Eye).Size() - Above * HandScale(Distance));
	}
	Distance = FMath::Max(Distance, 200.0);
	HandPlace.Distance = Distance;
	// Looking straight down there is no way over the ground: it stays turned as it was.
	const double Yaw = FVector2D(Sight.X, Sight.Y).SizeSquared() > 1e-8
		? FMath::RadiansToDegrees(FMath::Atan2(Sight.Y, Sight.X))
		: HandPlace.Shown.Rotator().Yaw;
	// A hand that holds something is held up from there, and is as large as where it is asks.
	const FVector At = Eye + Sight * Distance + FVector(0.0, 0.0, HandPlace.Lift);
	HandPlace.Shown = FTransform(FRotator(0.0, Yaw, 0.0), At, FVector(HandScale((At - Eye).Size())));
	Hand.SetPlace(HandPlace.Shown);
	// What it holds is held the same way.
	if (HandPlace.Held != 0)
	{
		if (FBW1PosedMesh* Held = Posed.Find(HandPlace.Held))
		{
			Held->SetPlace(HandPlace.Shown);
		}
		const TObjectPtr<UStaticMeshComponent>* Apart = ApartComponents.Find(HandPlace.Held);
		if (HandPlace.HeldAbout && Apart && *Apart)
		{
			(*Apart)->SetWorldTransform(*HandPlace.HeldAbout * HandPlace.Shown);
		}
	}
	// And what the game says by it goes with it across the picture.
	Hud.SetHandShift((HandPlace.Cursor - HandPlace.Mouse) * FVector2D(800.0, 600.0));
}

/** The good and evil advisors' meshes, AllMeshes then the help sprites (see bw1 export-meshes). */
static constexpr int32 AdvisorMeshes[2] = { 1255, 1254 };

void ABW1World::ApplyPosed(TConstArrayView<FBW1PosedRaw> Objects)
{
	TSet<uint32> Seen;
	for (const FBW1PosedRaw& P : Objects)
	{
		Seen.Add(P.Id);
		const int32 Mesh = P.Mesh;
		FBW1PosedMesh& Shown = Posed.FindOrAdd(P.Id);
		// The game draws its advisors over the world: they may stand in the ground.
		Shown.SetOnTop(Mesh == AdvisorMeshes[0] || Mesh == AdvisorMeshes[1]);
		// What the hand holds goes where the hand goes (see PlaceHand).
		const FTransform* Anchor = HandPlace.Anchor && P.Id == HandPlace.Held ? &*HandPlace.Anchor : nullptr;
		Shown.Apply(RootComponent, Mesh, P.Topology,
			TConstArrayView<FBW1HandVertexRaw>(P.Vertices, P.VertexCount), TConstArrayView<uint32>(P.Indices, P.IndexCount),
			[this, Mesh]() -> UMaterialInterface*
			{
				const UStaticMesh* Source = Meshes.IsValidIndex(Mesh) ? Meshes[Mesh].Get() : nullptr;
				return Source ? Source->GetMaterial(0) : nullptr;
			}, Anchor);
	}
	for (auto It = Posed.CreateIterator(); It; ++It)
	{
		if (!Seen.Contains(It.Key()))
		{
			It.Value().Destroy();
			It.RemoveCurrent();
		}
	}
}

void ABW1World::PosePosed(float Alpha)
{
	for (auto& [Id, Mesh] : Posed)
	{
		Mesh.Pose(Alpha);
	}
}

void ABW1World::ApplyEntities(TConstArrayView<FBW1EntityRaw> Entities)
{
	ApplyEffects(Entities);
	TMap<int32, TArray<FTransform>> ByMesh;
	TSet<uint32> Forested;
	TSet<uint32> Apart;
	for (const FBW1EntityRaw& E : Entities)
	{
		const FMatrix M(
			FPlane(E.AxisX[0], E.AxisX[1], E.AxisX[2], 0.0),
			FPlane(E.AxisY[0], E.AxisY[1], E.AxisY[2], 0.0),
			FPlane(E.AxisZ[0], E.AxisZ[1], E.AxisZ[2], 0.0),
			FPlane(E.Origin[0], E.Origin[1], E.Origin[2], 1.0));
		FTransform Transform(M);
		// A growing crop: part of its height is still under ground.
		if (E.Sink < 0.f && Meshes.IsValidIndex(E.Mesh) && Meshes[E.Mesh])
		{
			const double Height = Meshes[E.Mesh]->GetBoundingBox().Max.Z * Transform.GetScale3D().Z;
			Transform.AddToTranslation(FVector(0.0, 0.0, E.Sink * Height));
		}
		if (const FBW1Forest* Forest = Forests.Find(E.Mesh))
		{
			Forested.Add(E.Id);
			for (const TPair<int32, FTransform>& Tree : Plant(E, Transform, *Forest).Trees)
			{
				ByMesh.FindOrAdd(Tree.Key).Add(Tree.Value);
			}
			continue;
		}
		if (E.Flags & 2)
		{
			continue; // drawn posed (ApplyPosed)
		}
		// What the hand holds is drawn apart too: it goes where the hand goes (see PlaceHand).
		const bool bHeld = HandPlace.Anchor && E.Id == HandPlace.Held;
		if ((E.Cut < 1.f || E.Colour[3] > 0.f || bHeld) && Meshes.IsValidIndex(E.Mesh) && Meshes[E.Mesh])
		{
			Apart.Add(E.Id);
			ApplyApart(E.Id, E.Mesh, Transform, E.Cut, FLinearColor(E.Colour[0], E.Colour[1], E.Colour[2], E.Colour[3]));
			if (bHeld)
			{
				HandPlace.HeldAbout = Transform.GetRelativeTransform(*HandPlace.Anchor);
			}
			continue;
		}
		ByMesh.FindOrAdd(E.Mesh >= 0 && (E.Flags & 1) ? E.Mesh | MorphKey : E.Mesh).Add(Transform);
	}
	for (auto It = Planted.CreateIterator(); It; ++It)
	{
		if (!Forested.Contains(It.Key()))
		{
			It.RemoveCurrent();
		}
	}
	for (auto It = ApartComponents.CreateIterator(); It; ++It)
	{
		if (!Apart.Contains(It.Key()))
		{
			if (It.Value())
			{
				It.Value()->DestroyComponent();
			}
			It.RemoveCurrent();
		}
	}
	for (auto& [MeshIndex, Component] : MeshComponents)
	{
		if (Component && !ByMesh.Contains(MeshIndex) && Component->GetInstanceCount() > 0)
		{
			Component->ClearInstances();
		}
	}
	for (auto& [MeshIndex, Transforms] : ByMesh)
	{
		UInstancedStaticMeshComponent* C = ComponentFor(MeshIndex);
		if (!C)
		{
			continue;
		}
		if (C->GetInstanceCount() == Transforms.Num())
		{
			C->BatchUpdateInstancesTransforms(0, Transforms, /*bWorldSpace=*/true, /*bMarkRenderStateDirty=*/true);
		}
		else
		{
			C->ClearInstances();
			C->AddInstances(Transforms, /*bShouldReturnIndices=*/false, /*bWorldSpace=*/true);
		}
	}
}

void ABW1World::ApplyApart(uint32 Id, int32 Mesh, const FTransform& Transform, float Cut, const FLinearColor& Colour)
{
	TObjectPtr<UStaticMeshComponent>& C = ApartComponents.FindOrAdd(Id);
	UStaticMesh* Source = Meshes[Mesh];
	if (!C || C->GetStaticMesh() != Source)
	{
		if (C)
		{
			C->DestroyComponent();
		}
		// The mesh's own materials, on the master that cuts off above a height (made
		// by the BW1Import commandlet).
		static const TCHAR* CutPath = TEXT("/Game/Imported/Materials/M_ObjectCut.M_ObjectCut");
		UMaterialInterface* Master = LoadObject<UMaterialInterface>(nullptr, CutPath);
		UE_CLOG(!Master, LogBW1, Warning, TEXT("No cut material: run the BW1Import commandlet again"));
		C = NewObject<UStaticMeshComponent>(this);
		C->SetupAttachment(RootComponent);
		C->SetMobility(EComponentMobility::Movable);
		C->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		C->SetStaticMesh(Source);
		for (int32 i = 0; Master && i < Source->GetStaticMaterials().Num(); ++i)
		{
			UMaterialInterface* Own = Source->GetMaterial(i);
			UMaterialInstanceDynamic* Instance = UMaterialInstanceDynamic::Create(Master, this);
			UTexture* Texture = nullptr;
			if (Own && Own->GetTextureParameterValue(FHashedMaterialParameterInfo(TEXT("BaseTexture")), Texture) && Texture)
			{
				Instance->SetTextureParameterValue(TEXT("BaseTexture"), Texture);
			}
			FLinearColor Tint = FLinearColor::White;
			if (Own && Own->GetVectorParameterValue(FHashedMaterialParameterInfo(TEXT("Tint")), Tint))
			{
				Instance->SetVectorParameterValue(TEXT("Tint"), Tint);
			}
			// Fences and the like have gaps in their textures to see through.
			Instance->SetScalarParameterValue(TEXT("UseAlpha"), Own && Own->GetBlendMode() != BLEND_Opaque ? 1.f : 0.f);
			C->SetMaterial(i, Instance);
		}
		C->RegisterComponent();
	}
	C->SetWorldTransform(Transform);
	const bool bBall = Colour.A > 0.f && Source->GetName().Contains(TEXT("eye_ball"));
	if (bBall && C->GetNumChildrenComponents() == 0)
	{
		// The pupil, a dark dot on the front of the ball (a mesh's front is its -X).
		if (UStaticMesh* Sphere = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Sphere.Sphere")))
		{
			UStaticMeshComponent* Pupil = NewObject<UStaticMeshComponent>(this);
			Pupil->SetupAttachment(C);
			Pupil->SetMobility(EComponentMobility::Movable);
			Pupil->SetCollisionEnabled(ECollisionEnabled::NoCollision);
			Pupil->SetCastShadow(false);
			Pupil->SetStaticMesh(Sphere);
			Pupil->SetRelativeLocation(FVector(-1.55, 0.0, -0.1));
			Pupil->SetRelativeScale3D(FVector(0.02));
			Pupil->SetMaterial(0, C->GetMaterial(0));
			Pupil->RegisterComponent();
			if (UMaterialInstanceDynamic* Dark = UMaterialInstanceDynamic::Create(C->GetMaterial(0), this))
			{
				Dark->SetVectorParameterValue(TEXT("Tint"), FLinearColor(0.01f, 0.008f, 0.008f));
				Dark->SetScalarParameterValue(TEXT("Glow"), 0.f);
				Pupil->SetMaterial(0, Dark);
			}
		}
	}
	C->SetCastShadow(Colour.A <= 0.f);
	// The top, in world space: Cut of the way up from where it stands. The game
	// measures the height on a scale of its own: 27.16 m for the temple, whose mesh
	// is 22 m tall. Other buildings are taken to be the same.
	constexpr double GameHeightPerMesh = 27.16 / 22.02;
	const double Top = Transform.GetLocation().Z + Source->GetBoundingBox().Max.Z * GameHeightPerMesh * Cut * Transform.GetScale3D().Z;
	for (int32 i = 0; i < C->GetNumMaterials(); ++i)
	{
		if (UMaterialInstanceDynamic* Instance = Cast<UMaterialInstanceDynamic>(C->GetMaterial(i)))
		{
			Instance->SetScalarParameterValue(TEXT("CutTop"), Cut < 1.f ? float(Top) : 1e7f);
			if (Colour.A > 0.f)
			{
				// The game's colour suits the face the eye is on; an eyeball is paler. Sunk in
				// the head, they are shadowed black, so they glow a little of their own.
				FLinearColor Skin = FLinearColor::FromSRGBColor(Colour.ToFColor(false));
				Instance->SetVectorParameterValue(TEXT("Tint"), bBall ? FMath::Lerp(Skin, FLinearColor(0.8f, 0.76f, 0.7f), 0.7f) : Skin);
				Instance->SetScalarParameterValue(TEXT("Glow"), 0.45f);
			}
		}
	}
}

const ABW1World::FPlantedForest& ABW1World::Plant(const FBW1EntityRaw& Entity, const FTransform& Transform, const FBW1Forest& Forest)
{
	FPlantedForest& Stood = Planted.FindOrAdd(Entity.Id);
	if (Stood.bGrounded && Stood.Forest.Equals(Transform))
	{
		return Stood;
	}
	Stood.Forest = Transform;
	Stood.Trees.Reset(Forest.Trees.Num());
	Stood.bGrounded = true;
	auto Ground = [this](const FVector& At)
	{
		TOptional<float> Height;
		for (TActorIterator<ALandscapeProxy> Land(GetWorld()); Land && !Height; ++Land)
		{
			Height = Land->GetHeightAtLocation(At);
		}
		return Height;
	};
	const FVector Scale = Transform.GetScale3D();
	const double Yaw = Transform.Rotator().Yaw;
	for (const FBW1ForestTree& Tree : Forest.Trees)
	{
		// The game lays a forest over the land; its trees each stand on it. Until
		// the land can be asked they stand level with the forest, and are asked again.
		FVector At = Transform.TransformPosition(FVector(Tree.At.X, Tree.At.Y, 0.0));
		const double Step = 200.0;
		const TOptional<float> Here = Ground(At), East = Ground(At + FVector(Step, 0.0, 0.0)), North = Ground(At + FVector(0.0, Step, 0.0));
		if (Here && East && North)
		{
			// Nothing grows on a rock face, though the game's canopy covers it.
			if (FVector2D(*East - *Here, *North - *Here).Size() > Step * FMath::Tan(FMath::DegreesToRadians(ForestSteepest)))
			{
				continue;
			}
			At.Z = *Here;
		}
		Stood.bGrounded &= Here.IsSet();
		Stood.Trees.Emplace(Tree.Mesh, FTransform(FRotator(0.0, Yaw + Tree.Turn, 0.0), At, FVector(Tree.Scale * 0.5 * (Scale.X + Scale.Y))));
	}
	return Stood;
}

TOptional<FVector2D> ABW1World::GameCursor() const
{
	if (BenchCursor)
	{
		return BenchCursor;
	}
	UGameViewportClient* VC = GetWorld()->GetGameViewport();
	FVector2D Pos;
	if (!VC || !VC->Viewport || !VC->GetMousePosition(Pos))
	{
		return {};
	}
	const FIntPoint Size = VC->Viewport->GetSizeXY();
	if (Size.X <= 0 || Size.Y <= 0)
	{
		return {};
	}
	const FBox2D Rect = GameRect(Size);
	const FVector2D At = (Pos - Rect.Min) / Rect.GetSize();
	return FVector2D(FMath::Clamp(At.X, 0.0, 1.0), FMath::Clamp(At.Y, 0.0, 1.0));
}

bool ABW1World::TraceLand(const FVector& From, const FVector& Direction, FVector& OutHit) const
{
	constexpr double Far = 2e6;
	FHitResult Hit;
	if (GetWorld()->LineTraceSingleByChannel(Hit, From, From + Direction * Far, ECC_WorldStatic) && Hit.ImpactPoint.Z >= SeaLevel)
	{
		OutHit = Hit.ImpactPoint;
		return true;
	}
	// The sea, where the ray goes into it before it meets any land.
	if (Direction.Z < -1e-4 && From.Z > SeaLevel)
	{
		const double T = (SeaLevel - From.Z) / Direction.Z;
		OutHit = From + Direction * T;
		return T < Far;
	}
	return false;
}

double ABW1World::LandHeight(double X, double Y) const
{
	FHitResult Hit;
	const bool bHit = GetWorld()->LineTraceSingleByChannel(Hit, FVector(X, Y, 1e6), FVector(X, Y, -1e5), ECC_WorldStatic);
	return bHit ? FMath::Max(Hit.ImpactPoint.Z, double(SeaLevel)) : double(SeaLevel);
}

void ABW1World::TickCameraBench(bool bRecord)
{
	if (!bCameraBench || !Bridge || !Status.InGame || LastFrame == 0)
	{
		return;
	}
	const double Now = FPlatformTime::Seconds();
	if (BenchStart == 0.0)
	{
		// Time for the land to be drawn, and for our camera to take over if it is to.
		BenchStart = Now + 5.0;
		BenchCursor = FVector2D(0.5, 0.55);
	}
	const double T = Now - BenchStart;
	if (T < 0.0)
	{
		return;
	}
	struct FStep
	{
		double At;
		const TCHAR* Name;
		FKey Key;
		bool bDown;
	};
	static const FStep Steps[] = {
		{ 1.0, TEXT("wheel in"), EKeys::MouseScrollUp, true },
		{ 3.0, TEXT("wheel out"), EKeys::MouseScrollDown, true },
		{ 5.0, TEXT("middle down"), EKeys::MiddleMouseButton, true },
		{ 5.7, TEXT("middle up"), EKeys::MiddleMouseButton, false },
		{ 8.0, TEXT("left down"), EKeys::LeftMouseButton, true },
		{ 8.7, TEXT("left up"), EKeys::LeftMouseButton, false },
		{ 11.0, TEXT("key down"), EKeys::Left, true },
		{ 11.5, TEXT("key up"), EKeys::Left, false },
		// Shift is a camera move we leave to the game: it zooms in and springs back.
		{ 15.0, TEXT("shift down"), EKeys::LeftShift, true },
		{ 15.4, TEXT("shift up"), EKeys::LeftShift, false },
		// Out as far as the game lets the camera go, and further.
		{ 19.0, TEXT("far out"), EKeys::MouseScrollDown, true },
		{ 19.1, TEXT(""), EKeys::MouseScrollDown, true },
		{ 19.2, TEXT(""), EKeys::MouseScrollDown, true },
		{ 19.3, TEXT(""), EKeys::MouseScrollDown, true },
	};
	// With each button down, and once with none, the cursor goes an eighth of the
	// picture to the right in half a second, and back later.
	// Once more while the game moves the camera.
	const double Sweeps[][2] = { { 5.05, 6.5 }, { 8.05, 9.5 }, { 13.0, 14.5 }, { 15.2, 16.4 } };
	constexpr double End = 26.0;
	if (!bRecord)
	{
		double Across = 0.0;
		for (const double* Sweep : Sweeps)
		{
			if (T >= Sweep[0] && T < Sweep[1])
			{
				Across = FMath::Clamp((T - Sweep[0]) / 0.5, 0.0, 1.0);
			}
		}
		// The game put the cursor back where a sweep began: it stays there until the next one.
		bool bBack = false;
		for (const double* Sweep : Sweeps)
		{
			bBack |= BenchCursorBack >= Sweep[0] && BenchCursorBack < Sweep[1] && T < Sweep[1];
		}
		BenchCursor = FVector2D(0.5 + 0.125 * (bBack ? 0.0 : Across), 0.55);
		BenchEvent.Reset();
		if (T >= 13.0 && !bBenchHand)
		{
			bBenchHand = true;
			BenchEvent = TEXT("hand");
		}
		// The hand as it is drawn while the cursor moves, and once it is still.
		const TPair<double, const TCHAR*> Pictures[] = { { 13.3, TEXT("hand-moving") }, { 14.4, TEXT("hand-still") } };
		for (int32 i = 0; i < UE_ARRAY_COUNT(Pictures); ++i)
		{
			if (T >= Pictures[i].Key && BenchPictures == i)
			{
				++BenchPictures;
				const FString Name = FString::Printf(TEXT("%s-%s.png"), Pictures[i].Value, bNativeCamera ? TEXT("native") : TEXT("game"));
				FScreenshotRequest::RequestScreenshot(ResolveProjectPath(TEXT("../../local/camera-bench")) / Name, /*bShowUI=*/false, /*bAddFilenameSuffix=*/false);
			}
		}
		while (BenchStep < UE_ARRAY_COUNT(Steps) && T >= Steps[BenchStep].At)
		{
			const FStep& Step = Steps[BenchStep++];
			BenchEvent = Step.Name;
			HandleKey(Step.Key, Step.bDown ? IE_Pressed : IE_Released);
		}
		return;
	}
	const FVector Eye = Camera->GetComponentLocation();
	const FRotator Looks = Camera->GetComponentRotation();
	FVector Under = FVector::ZeroVector;
	const FBW1Pose Pose{ Eye, Eye + Looks.Vector() * 100.0 };
	TraceLand(Eye, FBW1NativeCamera::CursorRay(Pose, *BenchCursor, Camera->FieldOfView, GameAspect), Under);
	// Where the hand's point (see FHandPlace) is in the picture, as the cursor is:
	// as it is shown, and as the game had it in its last frame.
	const FRotationMatrix View(Looks);
	const double Half = FMath::Tan(FMath::DegreesToRadians(Camera->FieldOfView * 0.5));
	const auto InPicture = [&](const FVector& World)
	{
		const FVector To = World - Eye;
		const double Ahead = To.Dot(View.GetUnitAxis(EAxis::X));
		return Ahead > 1.0
			? FVector2D(0.5 + 0.5 * To.Dot(View.GetUnitAxis(EAxis::Y)) / Ahead / Half, 0.5 - 0.5 * To.Dot(View.GetUnitAxis(EAxis::Z)) / Ahead / Half * GameAspect)
			: FVector2D(-1.0, -1.0);
	};
	FVector2D HandAt(-1.0, -1.0), GameHandAt(-1.0, -1.0);
	double HandFar = 0.0, GameHandFar = 0.0, HandApart = 0.0;
	if (Hand.IsShown() && Status.HandPlaced)
	{
		// The point of it that is under the mouse: the hand, less how far it is held up.
		const FVector GamePoint(Status.HandAt[0], Status.HandAt[1], Status.HandAt[2] - Status.HandLift);
		if (Status.Frame != BenchHandFrame)
		{
			BenchHandFrom = BenchHandFrame != 0 ? BenchHandShown : GamePoint;
			BenchHandTo = GamePoint;
			BenchHandFrame = Status.Frame;
		}
		// Without our own placing, the hand is on its way from one frame's place to the next's.
		const float Alpha = FMath::Clamp(float((Now - CameraBlendStart) / CameraBlendDuration), 0.f, 1.f);
		BenchHandShown = HandPlace.Anchor && Hand.IsAnchored() ? HandPlace.Shown.GetLocation() - FVector(0.0, 0.0, HandPlace.Lift) : FMath::Lerp(BenchHandFrom, BenchHandTo, double(Alpha));
		HandAt = InPicture(BenchHandShown);
		GameHandAt = InPicture(GamePoint);
		HandFar = (BenchHandShown - Eye).Size();
		GameHandFar = (GamePoint - FVector(Status.Camera.Eye[0], Status.Camera.Eye[1], Status.Camera.Eye[2])).Size();
		// How far the hand as we place it is from the game's own, anywhere within a metre of its point.
		if (HandPlace.Anchor && Hand.IsAnchored())
		{
			for (const FVector& Of : { FVector(100, 0, 0), FVector(-100, 0, 0), FVector(0, 100, 0), FVector(0, -100, 0), FVector(0, 0, 100), FVector(0, 0, -100) })
			{
				const FVector Theirs = HandPlace.Anchor->GetLocation() + Of;
				HandApart = FMath::Max(HandApart, FVector::Dist(HandPlace.Shown.TransformPosition(HandPlace.Anchor->InverseTransformPosition(Theirs)), Theirs));
			}
		}
	}
	else
	{
		BenchHandFrame = 0;
	}
	BenchRows.Add(FString::Printf(TEXT("%.4f,%s,%.5f,%.5f,%.2f,%.2f,%.2f,%.4f,%.4f,%d,%llu,%.2f,%.2f,%.2f,%.5f,%.5f,%.5f,%.5f,%.1f,%.1f,%u,%.2f"), T, *BenchEvent, BenchCursor->X, BenchCursor->Y,
		Eye.X, Eye.Y, Eye.Z, Looks.Yaw, Looks.Pitch, int32(NativeCamera.GetAuthority() == FBW1NativeCamera::EAuthority::Native), Status.Frame,
		Under.X, Under.Y, Under.Z, HandAt.X, HandAt.Y, GameHandAt.X, GameHandAt.Y, HandFar, GameHandFar, Status.HandState, HandApart));
	if (T > End)
	{
		bCameraBench = false;
		const FString Path = ResolveProjectPath(TEXT("../../local/camera-bench")) / (bNativeCamera ? TEXT("native.csv") : TEXT("game.csv"));
		BenchRows.Insert(TEXT("t,event,u,v,eye_x,eye_y,eye_z,yaw,pitch,native,game_frame,under_x,under_y,under_z,hand_u,hand_v,game_hand_u,game_hand_v,hand_far,game_hand_far,hand_state,hand_apart"), 0);
		FFileHelper::SaveStringArrayToFile(BenchRows, *Path);
		UE_LOG(LogBW1, Display, TEXT("Saved the camera bench to %s"), *Path);
		UKismetSystemLibrary::QuitGame(this, nullptr, EQuitPreference::Quit, false);
	}
}

void ABW1World::ForwardMouse()
{
	const TOptional<FVector2D> Cursor = GameCursor();
	// Not for less than about half a pixel of the game's picture.
	if (!Cursor || Cursor->Equals(LastMouse, 5e-4))
	{
		return;
	}
	LastMouse = *Cursor;
	Bridge->MouseMove(float(Cursor->X), float(Cursor->Y), GameAspect);
}

void ABW1World::TickNativeCamera(float DeltaSeconds, float Alpha)
{
	FBW1NativeCamera::FFrame Frame;
	Frame.Now = FPlatformTime::Seconds();
	Frame.DeltaSeconds = DeltaSeconds;
	Frame.Cursor = GameCursor();
	Frame.FovDeg = Camera->FieldOfView;
	Frame.Aspect = GameAspect;
	// The game's camera as ApplyCamera has just shown it.
	Frame.Game.Eye = Camera->GetComponentLocation();
	for (int32 i = 0; i < 3; ++i)
	{
		Frame.Game.Focus[i] = FMath::Lerp(PrevCamera.Focus[i], NextCamera.Focus[i], Alpha);
	}
	Frame.GameFrame = Status.Frame;
	Frame.Link = Status.Linked ? &Status.Link : nullptr;

	const FBW1NativeCamera::FShown Shown = NativeCamera.Tick(Frame);
	// Before this frame's mouse (see ForwardMouse): the game then has them together.
	if (Shown.bDrive)
	{
		Bridge->CameraDrive(Shown.Pose.Eye, Shown.Pose.Focus, Shown.Sample);
	}
	else if (bDrivingCamera)
	{
		Bridge->CameraRelease();
	}
	bDrivingCamera = Shown.bDrive;
	const FVector Dir = Shown.Pose.Focus - Shown.Pose.Eye;
	if (!Dir.IsNearlyZero())
	{
		Camera->SetWorldLocationAndRotation(Shown.Pose.Eye, Dir.Rotation());
	}
}

void ABW1World::ShapeWindow()
{
	// Give a windowed game the game's shape, keeping its height. Done after start-up,
	// since the engine applies its own resolution once the world is running.
	UGameViewportClient* VC = GetWorld()->GetGameViewport();
	const TSharedPtr<SWindow> Window = VC ? VC->GetWindow() : nullptr;
	if (!Window || Window->GetWindowMode() != EWindowMode::Windowed)
	{
		return;
	}
	const FVector2D Size = Window->GetClientSizeInScreen();
	if (Size.Y > 0 && !FMath::IsNearlyEqual(Size.X / Size.Y, double(GameAspect), 0.01))
	{
		Window->Resize(FVector2D(FMath::RoundToDouble(Size.Y * GameAspect), Size.Y));
	}
}

FBox2D ABW1World::GameRect(FIntPoint Size) const
{
	const double W = Size.X, H = Size.Y;
	if (W / H > GameAspect)
	{
		const double Inner = H * GameAspect;
		return FBox2D(FVector2D((W - Inner) * 0.5, 0.0), FVector2D((W + Inner) * 0.5, H));
	}
	const double Inner = W / GameAspect;
	return FBox2D(FVector2D(0.0, (H - Inner) * 0.5), FVector2D(W, (H + Inner) * 0.5));
}

void ABW1World::SetShowOriginal(bool bOn)
{
	bShowOriginal = bOn;
	if (Bridge)
	{
		Bridge->SetOriginal(bOn);
	}
	// The overlay draws its own bars; a constrained camera would clip the canvas to
	// its view (placed at the window's corner while world rendering is off).
	Camera->bConstrainAspectRatio = !bOn;
	// Our scene is hidden behind the original frame anyway; skip drawing it.
	if (UGameViewportClient* VC = GetWorld()->GetGameViewport())
	{
		VC->bDisableWorldRendering = bOn;
	}
}

void ABW1World::UpdateOriginalTexture()
{
	uint32 W = 0, H = 0;
	uint64 Serial = 0;
	const uint8* Pixels = Bridge->Frame(W, H, Serial);
	if (!Pixels || W == 0 || H == 0 || Serial == OriginalSerial)
	{
		return;
	}
	OriginalSerial = Serial;
	GameAspect = float(W) / float(H);
	Camera->SetAspectRatio(GameAspect);
	if (!OriginalTexture || OriginalTexture->GetSizeX() != int32(W) || OriginalTexture->GetSizeY() != int32(H))
	{
		OriginalTexture = UTexture2D::CreateTransient(W, H, PF_R8G8B8A8);
		OriginalTexture->SRGB = true;
		OriginalTexture->Filter = TF_Bilinear;
		OriginalTexture->UpdateResource();
	}
	// The render thread reads the pixels later, so hand it its own copy.
	const int64 Bytes = int64(W) * H * 4;
	uint8* Copy = static_cast<uint8*>(FMemory::Malloc(Bytes));
	FMemory::Memcpy(Copy, Pixels, Bytes);
	FUpdateTextureRegion2D* Region = new FUpdateTextureRegion2D(0, 0, 0, 0, W, H);
	OriginalTexture->UpdateTextureRegions(0, 1, Region, W * 4, 4, Copy,
		[](uint8* Data, const FUpdateTextureRegion2D* Regions)
		{
			FMemory::Free(Data);
			delete Regions;
		});
}

void ABW1World::DrawOverlay(UCanvas* Canvas)
{
	if (!Canvas)
	{
		return;
	}
	if (!bShowOriginal)
	{
		const UGameViewportClient* VC = GetWorld()->GetGameViewport();
		const FIntPoint Pixels = VC && VC->Viewport ? VC->Viewport->GetSizeXY() : FIntPoint(Canvas->SizeX, Canvas->SizeY);
		const float Scale = Canvas->GetDPIScale();
		const FBox2D PixelRect = GameRect(Pixels);
		APlayerController* PC = GetWorld()->GetFirstPlayerController();
		const auto Project = [PC, Scale](const FVector& At, FVector2D& OnCanvas)
		{
			FVector2D Pixel;
			if (!PC || !UGameplayStatics::ProjectWorldToScreen(PC, At, Pixel))
			{
				return false;
			}
			OnCanvas = Pixel / Scale;
			return true;
		};
		const auto Ground = [this](double X, double Y)
		{
			FHitResult Hit;
			const bool bHit = GetWorld()->LineTraceSingleByChannel(Hit, FVector(X, Y, 1e6), FVector(X, Y, -1e5), ECC_WorldStatic);
			return bHit ? Hit.ImpactPoint.Z : 0.0;
		};
		Hud.Draw(Canvas, FBox2D(PixelRect.Min / Scale, PixelRect.Max / Scale), GetWorld()->GetRealTimeSeconds(), Project, Ground);
		return;
	}
	// The canvas can be sized to the camera's 4:3 view rather than the window, so
	// lay out against the viewport, and in DPI-scaled units (points on Retina).
	const UGameViewportClient* VC = GetWorld()->GetGameViewport();
	const FIntPoint Pixels = VC && VC->Viewport ? VC->Viewport->GetSizeXY() : FIntPoint(Canvas->SizeX, Canvas->SizeY);
	const float Scale = Canvas->GetDPIScale();
	const FVector2D Full(Pixels.X / Scale, Pixels.Y / Scale);
	const FBox2D PixelRect = GameRect(Pixels);
	const FBox2D Rect(PixelRect.Min / Scale, PixelRect.Max / Scale);
	// With world rendering off nothing clears the viewport, so paint the bars too.
	Canvas->SetDrawColor(FColor::Black);
	Canvas->DrawTile(Canvas->DefaultTexture, 0, 0, Full.X, Full.Y, 0, 0, 1, 1);
	if (OriginalTexture)
	{
		Canvas->SetDrawColor(FColor::White);
		const FVector2D Size = Rect.GetSize();
		Canvas->DrawTile(OriginalTexture, Rect.Min.X, Rect.Min.Y, Size.X, Size.Y, 0, 0, OriginalTexture->GetSizeX(), OriginalTexture->GetSizeY(), BLEND_Opaque);
	}
}

bool ABW1World::HandleKey(const FKey& Key, EInputEvent Event)
{
	if (!Bridge || !bForwardInput || (Event != IE_Pressed && Event != IE_Released))
	{
		return false;
	}
	const bool bDown = Event == IE_Pressed;
	// Ours: Cmd+P saves the game's frame and our render of it.
	const UGameViewportClient* VC = GetWorld()->GetGameViewport();
	if (Key == EKeys::P && bDown && VC && VC->Viewport
		&& (VC->Viewport->KeyState(EKeys::LeftCommand) || VC->Viewport->KeyState(EKeys::RightCommand)))
	{
		StartCompare();
		return true;
	}
	if (Key == EKeys::Tab)
	{
		// Ours: switches between this renderer and the game's own frames.
		if (bDown && Compare == ECompare::Idle)
		{
			SetShowOriginal(!bShowOriginal);
		}
		return true;
	}
	UE_LOG(LogBW1, Verbose, TEXT("Forwarding %s %s"), *Key.ToString(), bDown ? TEXT("down") : TEXT("up"));
	if (Key == EKeys::LeftMouseButton || Key == EKeys::RightMouseButton || Key == EKeys::MiddleMouseButton)
	{
		ForwardMouse();
		const uint32 Button = Key == EKeys::LeftMouseButton ? 0 : Key == EKeys::RightMouseButton ? 1 : 2;
		Bridge->MouseButton(Button, bDown);
		// The game gets everything, as ever; our camera makes of it what it does.
		NativeCamera.Button(Button, bDown, GameCursor(), bLandUnderHand, FPlatformTime::Seconds());
		if (Button == 2 && bNativeCamera)
		{
			// The hand stays where the middle button went down (see FHandPlace).
			if (bDown)
			{
				HandPlace.Pinned = HandPlace.Cursor;
				HandPlace.PinnedAt = FPlatformTime::Seconds();
			}
			// The game puts its cursor back there now (CameraModeNew3::Update), and
			// the hand goes on from there. Not to wait for word of that, put ours
			// there too, and tell the game where it is in any case.
			else if (HandPlace.Pinned)
			{
				CursorForeseen = HandPlace.Pinned;
				CursorForeseenAt = FPlatformTime::Seconds();
				MoveCursor(*HandPlace.Pinned);
				LastMouse = FVector2D(-1.0, -1.0);
				HandPlace.Pinned.Reset();
			}
		}
		return true;
	}
	if (Key == EKeys::MouseScrollUp || Key == EKeys::MouseScrollDown)
	{
		if (bDown)
		{
			Bridge->Wheel(Key == EKeys::MouseScrollUp ? 120 : -120);
			NativeCamera.Wheel(Key == EKeys::MouseScrollUp ? 1 : -1, FPlatformTime::Seconds());
		}
		return true;
	}
	if (const uint32 Vk = BW1VirtualKeyFor(Key))
	{
		using EArrow = FBW1NativeCamera::EKey;
		const TPair<FKey, EArrow> Arrows[] = { { EKeys::Left, EArrow::Left }, { EKeys::Right, EArrow::Right }, { EKeys::Up, EArrow::Up }, { EKeys::Down, EArrow::Down } };
		NativeCamera.OtherInput();
		for (const TPair<FKey, EArrow>& Arrow : Arrows)
		{
			if (Key == Arrow.Key)
			{
				NativeCamera.Key(Arrow.Value, bDown);
			}
		}
		Bridge->Key(Vk, bDown);
		return true;
	}
	return false;
}

void ABW1World::StartCompare()
{
	if (!Bridge || Compare != ECompare::Idle)
	{
		return;
	}
	UGameViewportClient* VC = GetWorld()->GetGameViewport();
	FVector2D Mouse;
	CompareCursor = FVector2D(-1.0, -1.0);
	if (VC && VC->Viewport && VC->GetMousePosition(Mouse))
	{
		const FBox2D Rect = GameRect(VC->Viewport->GetSizeXY());
		CompareCursor = (Mouse - Rect.Min) / Rect.GetSize();
	}
	bCompareFromOriginal = bShowOriginal;
	if (bShowOriginal)
	{
		SetShowOriginal(false);
	}
	if (bNativeCamera)
	{
		// The game keeps the pose it has; our camera takes it up again afterwards.
		NativeCamera.Reset();
		Bridge->CameraRelease();
		bDrivingCamera = false;
	}
	Bridge->SetHold(true);
	Compare = ECompare::AwaitingHold;
	CompareDeadline = FPlatformTime::Seconds() + 10.0;
}

void ABW1World::TickCompare()
{
	if (bCompareCheckpointPending && Bridge)
	{
		FString CheckpointError;
		const int32 State = Bridge->CheckpointState(CheckpointError);
		if (State != 1)
		{
			bCompareCheckpointPending = false;
			if (State < 0)
			{
				const FString Message = FString::Printf(TEXT("Could not save the game checkpoint: %s"), *CheckpointError);
				UE_LOG(LogBW1, Error, TEXT("%s"), *Message);
				if (GEngine)
				{
					GEngine->AddOnScreenDebugMessage(-1, 8.f, FColor::Red, Message);
				}
			}
		}
	}
	if (Compare == ECompare::Idle)
	{
		if (bQuitAfterCompare && !bCompareCheckpointPending)
		{
			bQuitAfterCompare = false;
			UKismetSystemLibrary::QuitGame(this, nullptr, EQuitPreference::Quit, false);
		}
		return;
	}
	if (!Bridge || FPlatformTime::Seconds() > CompareDeadline)
	{
		FinishCompare(TEXT("Comparison failed: the game presented no frame"));
		return;
	}
	if (Compare == ECompare::Settling && --CompareFramesLeft <= 0)
	{
		Compare = ECompare::AwaitingScreenshot;
		ScreenshotHandle = UGameViewportClient::OnScreenshotCaptured().AddUObject(this, &ABW1World::SaveCompare);
		// With the subtitles and prompts, which the original has too, but not the
		// engine's own messages.
		bCompareScreenMessages = GAreScreenMessagesEnabled;
		GAreScreenMessagesEnabled = false;
		FScreenshotRequest::RequestScreenshot(/*bShowUI=*/true);
	}
}

void ABW1World::SaveCompare(int32 Width, int32 Height, const TArray<FColor>& Rendered)
{
	if (Compare != ECompare::AwaitingScreenshot || !Bridge)
	{
		return;
	}
	GAreScreenMessagesEnabled = bCompareScreenMessages;
	uint32 GameW = 0, GameH = 0;
	uint64 Serial = 0;
	const uint8* Pixels = Bridge->Frame(GameW, GameH, Serial);
	const UGameViewportClient* VC = GetWorld()->GetGameViewport();
	if (!Pixels || !VC || !VC->Viewport || Rendered.Num() != Width * Height)
	{
		FinishCompare(TEXT("Comparison failed: nothing to save"));
		return;
	}

	TArray<FColor> Original;
	Original.SetNumUninitialized(GameW * GameH);
	for (int32 i = 0; i < Original.Num(); ++i)
	{
		Original[i] = FColor(Pixels[i * 4], Pixels[i * 4 + 1], Pixels[i * 4 + 2], 255);
	}

	// Cut our picture out of any letterbox bars.
	const FBox2D Rect = GameRect(FIntPoint(Width, Height));
	const int32 X0 = FMath::Clamp(FMath::RoundToInt(Rect.Min.X), 0, Width - 1);
	const int32 Y0 = FMath::Clamp(FMath::RoundToInt(Rect.Min.Y), 0, Height - 1);
	const int32 W = FMath::Clamp(FMath::RoundToInt(Rect.GetSize().X), 1, Width - X0);
	const int32 H = FMath::Clamp(FMath::RoundToInt(Rect.GetSize().Y), 1, Height - Y0);
	TArray<FColor> Ours;
	Ours.SetNumUninitialized(W * H);
	for (int32 y = 0; y < H; ++y)
	{
		for (int32 x = 0; x < W; ++x)
		{
			FColor C = Rendered[(Y0 + y) * Width + X0 + x];
			C.A = 255;
			Ours[y * W + x] = C;
		}
	}

	// Side by side: the original (left) scaled to the height of ours.
	const int32 ScaledW = FMath::RoundToInt(float(GameW) * H / GameH);
	TArray<FColor> Scaled;
	Scaled.SetNumUninitialized(ScaledW * H);
	FImageUtils::ImageResize(GameW, GameH, Original, ScaledW, H, Scaled, /*bLinearSpace=*/false);
	const int32 Gap = 8;
	const int32 BothW = ScaledW + Gap + W;
	TArray<FColor> Both;
	Both.Init(FColor::Magenta, BothW * H);
	for (int32 y = 0; y < H; ++y)
	{
		FMemory::Memcpy(&Both[y * BothW], &Scaled[y * ScaledW], ScaledW * sizeof(FColor));
		FMemory::Memcpy(&Both[y * BothW + ScaledW + Gap], &Ours[y * W], W * sizeof(FColor));
	}

	const FString& Dir = CompareDir;
	auto Save = [&Dir](const TCHAR* Name, const TArray<FColor>& Data, int32 SizeX, int32 SizeY)
	{
		return FImageUtils::SaveImageByExtension(*(Dir / Name), FImageView(Data.GetData(), SizeX, SizeY));
	};
	bool bOk = Save(TEXT("original.png"), Original, GameW, GameH);
	bOk &= Save(TEXT("renderer.png"), Ours, W, H);
	bOk &= Save(TEXT("side-by-side.png"), Both, BothW, H);

	// What was on screen, to trace a visual problem to a mesh. Positions are Unreal cm.
	const FBW1CameraRaw& Cam = Status.Camera;
	const FBW1SkyRaw& Time = Status.Sky;
	FString Info = FString::Printf(TEXT("{\n  \"frame\": %llu,\n  \"virtual_s\": %.3f,\n  \"cursor\": [%.4f, %.4f],\n")
		TEXT("  \"camera\": { \"eye\": [%.1f, %.1f, %.1f], \"focus\": [%.1f, %.1f, %.1f], \"fov_deg\": %.2f },\n")
		TEXT("  \"sky\": { \"hour\": %.4f, \"night\": %.4f, \"dusk_start\": %.4f, \"dusk_end\": %.4f, \"day\": %.4f, \"moon\": %.4f, ")
		TEXT("\"sky_tint\": [%.4f, %.4f, %.4f], \"light_tint\": [%.4f, %.4f, %.4f] },\n")
		TEXT("  \"entities\": ["),
		Status.Frame, Status.VirtualSeconds, CompareCursor.X, CompareCursor.Y,
		Cam.Eye[0], Cam.Eye[1], Cam.Eye[2], Cam.Focus[0], Cam.Focus[1], Cam.Focus[2], Cam.FovDeg,
		Time.Hour, Time.Night, Time.DuskStart, Time.DuskEnd, Time.Day, Time.Moon,
		Time.SkyTint[0], Time.SkyTint[1], Time.SkyTint[2], Time.LightTint[0], Time.LightTint[1], Time.LightTint[2]);
	for (int32 i = 0; i < CompareEntities.Num(); ++i)
	{
		const FBW1EntityRaw& E = CompareEntities[i];
		const UStaticMesh* Mesh = Meshes.IsValidIndex(E.Mesh) ? Meshes[E.Mesh].Get() : nullptr;
		Info += FString::Printf(TEXT("%s\n    { \"mesh\": %d, \"asset\": \"%s\", \"type\": %u, \"id\": %u, \"flags\": %u, \"sink\": %.3f, \"cut\": %.3f, \"colour\": [%.3f, %.3f, %.3f, %.3f], \"origin\": [%.1f, %.1f, %.1f], ")
			TEXT("\"axes\": [%.5f, %.5f, %.5f, %.5f, %.5f, %.5f, %.5f, %.5f, %.5f] }"),
			i ? TEXT(",") : TEXT(""), E.Mesh, Mesh ? *Mesh->GetName() : TEXT(""), E.ObjectType, E.Id, E.Flags, E.Sink, E.Cut, E.Colour[0], E.Colour[1], E.Colour[2], E.Colour[3],
			E.Origin[0], E.Origin[1], E.Origin[2], E.AxisX[0], E.AxisX[1], E.AxisX[2], E.AxisY[0], E.AxisY[1], E.AxisY[2],
			E.AxisZ[0], E.AxisZ[1], E.AxisZ[2]);
	}
	Info += TEXT("\n  ],\n  \"mists\": [");
	for (int32 i = 0; i < CompareMists.Num(); ++i)
	{
		const FBW1MistRaw& P = CompareMists[i];
		Info += FString::Printf(TEXT("%s\n    { \"id\": %u, \"origin\": [%.1f, %.1f, %.1f], \"radius_cm\": %.1f, \"height\": %.3f, \"color\": [%.4f, %.4f, %.4f, %.4f] }"),
			i ? TEXT(",") : TEXT(""), P.Id, P.Origin[0], P.Origin[1], P.Origin[2], P.RadiusCm, P.Height, P.Color[0], P.Color[1], P.Color[2], P.Color[3]);
	}
	Info += TEXT("\n  ]");
	// The hand as the game posed it, each vertex's position, normal and UV in a row.
	if (!CompareHandVertices.IsEmpty())
	{
		Info += FString::Printf(TEXT(",\n  \"hand\": {\n    \"mesh\": %d,\n    \"vertices\": ["), CompareHandMesh);
		for (int32 i = 0; i < CompareHandVertices.Num(); ++i)
		{
			const FBW1HandVertexRaw& V = CompareHandVertices[i];
			Info += FString::Printf(TEXT("%s\n      [%.2f, %.2f, %.2f, %.4f, %.4f, %.4f, %.5f, %.5f]"), i ? TEXT(",") : TEXT(""),
				V.Position[0], V.Position[1], V.Position[2], V.Normal[0], V.Normal[1], V.Normal[2], V.UV[0], V.UV[1]);
		}
		Info += TEXT("\n    ],\n    \"indices\": [");
		for (int32 i = 0; i < CompareHandIndices.Num(); ++i)
		{
			Info += FString::Printf(TEXT("%s%u"), i ? TEXT(", ") : TEXT(""), CompareHandIndices[i]);
		}
		Info += TEXT("]\n  }");
	}
	Info += TEXT("\n}\n");
	bOk &= FFileHelper::SaveStringToFile(Info, *(Dir / TEXT("info.json")));

	FinishCompare(bOk ? FString::Printf(TEXT("Saved comparison to %s"), *Dir)
		: FString::Printf(TEXT("Comparison failed: could not write to %s"), *Dir));
}

void ABW1World::FinishCompare(const FString& Message)
{
	UGameViewportClient::OnScreenshotCaptured().Remove(ScreenshotHandle);
	Compare = ECompare::Idle;
	CompareEntities.Empty();
	CompareMists.Empty();
	CompareHandVertices.Empty();
	CompareHandIndices.Empty();
	if (Bridge)
	{
		Bridge->SetHold(false);
		if (bCompareFromOriginal)
		{
			SetShowOriginal(true);
		}
	}
	UE_LOG(LogBW1, Display, TEXT("%s"), *Message);
	if (GEngine)
	{
		GEngine->AddOnScreenDebugMessage(int32(GetUniqueID()) + 1, 4.f, FColor::Green, Message);
	}
}

bool ABW1World::LoadReplay(const FString& Dir)
{
	FString Text;
	TSharedPtr<FJsonObject> Info;
	if (!FFileHelper::LoadFileToString(Text, *(Dir / TEXT("info.json")))
		|| !FJsonSerializer::Deserialize(TJsonReaderFactory<>::Create(Text), Info) || !Info)
	{
		return false;
	}
	auto Numbers = [](const TSharedPtr<FJsonObject>& Object, const TCHAR* Field, float* Out, int32 Count)
	{
		const TArray<TSharedPtr<FJsonValue>>* Values = nullptr;
		if (!Object->TryGetArrayField(Field, Values) || Values->Num() != Count)
		{
			return false;
		}
		for (int32 i = 0; i < Count; ++i)
		{
			Out[i] = float((*Values)[i]->AsNumber());
		}
		return true;
	};
	const TSharedPtr<FJsonObject> Camera_ = Info->GetObjectField(TEXT("camera"));
	FBW1CameraRaw Cam = {};
	if (!Numbers(Camera_, TEXT("eye"), Cam.Eye, 3) || !Numbers(Camera_, TEXT("focus"), Cam.Focus, 3))
	{
		return false;
	}
	Cam.FovDeg = float(Camera_->GetNumberField(TEXT("fov_deg")));

	TArray<FBW1EntityRaw> Entities;
	for (const TSharedPtr<FJsonValue>& Value : Info->GetArrayField(TEXT("entities")))
	{
		const TSharedPtr<FJsonObject> J = Value->AsObject();
		FBW1EntityRaw E = {};
		E.Mesh = int32(J->GetNumberField(TEXT("mesh")));
		J->TryGetNumberField(TEXT("id"), E.Id);
		J->TryGetNumberField(TEXT("flags"), E.Flags);
		// Poses are not recorded: draw animated objects as they stand.
		E.Flags &= ~2u;
		J->TryGetNumberField(TEXT("sink"), E.Sink);
		E.Cut = 1.f;
		J->TryGetNumberField(TEXT("cut"), E.Cut);
		Numbers(J, TEXT("colour"), E.Colour, 4);
		Numbers(J, TEXT("origin"), E.Origin, 3);
		// Older comparisons recorded no orientation.
		float Axes[9] = { 1, 0, 0, 0, 1, 0, 0, 0, 1 };
		Numbers(J, TEXT("axes"), Axes, 9);
		FMemory::Memcpy(E.AxisX, Axes, sizeof(E.AxisX));
		FMemory::Memcpy(E.AxisY, Axes + 3, sizeof(E.AxisY));
		FMemory::Memcpy(E.AxisZ, Axes + 6, sizeof(E.AxisZ));
		Entities.Add(E);
	}
	PrevCamera = Cam;
	ApplyCamera(Cam, 1.f);
	ApplyEntities(Entities);
	// Older comparisons recorded no mist either.
	TArray<FBW1MistRaw> Patches;
	const TArray<TSharedPtr<FJsonValue>>* MistValues = nullptr;
	if (Info->TryGetArrayField(TEXT("mists"), MistValues))
	{
		for (const TSharedPtr<FJsonValue>& Value : *MistValues)
		{
			const TSharedPtr<FJsonObject> J = Value->AsObject();
			FBW1MistRaw P = {};
			P.Height = 1.f;
			J->TryGetNumberField(TEXT("id"), P.Id);
			J->TryGetNumberField(TEXT("radius_cm"), P.RadiusCm);
			J->TryGetNumberField(TEXT("height"), P.Height);
			if (Numbers(J, TEXT("origin"), P.Origin, 3) && Numbers(J, TEXT("color"), P.Color, 4))
			{
				Patches.Add(P);
			}
		}
	}
	ApplyMists(Patches);
	// Nor the hand.
	const TSharedPtr<FJsonObject>* HandInfo = nullptr;
	if (Info->TryGetObjectField(TEXT("hand"), HandInfo))
	{
		TArray<FBW1HandVertexRaw> Vertices;
		TArray<uint32> Indices;
		for (const TSharedPtr<FJsonValue>& Value : (*HandInfo)->GetArrayField(TEXT("vertices")))
		{
			const TArray<TSharedPtr<FJsonValue>>& Row = Value->AsArray();
			if (Row.Num() == 8)
			{
				FBW1HandVertexRaw V;
				float* Out[8] = { &V.Position[0], &V.Position[1], &V.Position[2], &V.Normal[0], &V.Normal[1], &V.Normal[2], &V.UV[0], &V.UV[1] };
				for (int32 K = 0; K < 8; ++K)
				{
					*Out[K] = float(Row[K]->AsNumber());
				}
				Vertices.Add(V);
			}
		}
		for (const TSharedPtr<FJsonValue>& Value : (*HandInfo)->GetArrayField(TEXT("indices")))
		{
			Indices.Add(uint32(Value->AsNumber()));
		}
		ApplyHand(int32((*HandInfo)->GetNumberField(TEXT("mesh"))), 1, Vertices, Indices);
		PoseHand(1.f);
	}
	// Older comparisons recorded no time of day: they keep the sky's own, which is noon.
	const TSharedPtr<FJsonObject>* Time = nullptr;
	if (Sky && Info->TryGetObjectField(TEXT("sky"), Time))
	{
		FBW1SkyRaw At = Sky->GetTime();
		(*Time)->TryGetNumberField(TEXT("hour"), At.Hour);
		(*Time)->TryGetNumberField(TEXT("night"), At.Night);
		(*Time)->TryGetNumberField(TEXT("dusk_start"), At.DuskStart);
		(*Time)->TryGetNumberField(TEXT("dusk_end"), At.DuskEnd);
		(*Time)->TryGetNumberField(TEXT("day"), At.Day);
		(*Time)->TryGetNumberField(TEXT("moon"), At.Moon);
		Numbers(*Time, TEXT("sky_tint"), At.SkyTint, 3);
		Numbers(*Time, TEXT("light_tint"), At.LightTint, 3);
		Sky->SetTime(At, /*bAtOnce=*/true);
	}
	ReplayDir = Dir;
	ReplayFramesLeft = 150;
	return true;
}

void ABW1World::TickReplay()
{
	// The frames are counted once everything in view has its shaders and textures:
	// until then things are drawn with stand-ins. Not waited for forever, though.
	bool bLoading = IStreamingManager::Get().GetNumWantingResources() > 0;
#if WITH_EDITOR
	bLoading |= (GShaderCompilingManager && GShaderCompilingManager->IsCompiling())
		|| FTextureCompilingManager::Get().GetNumRemainingTextures() > 0;
#endif
	if (!ReplayDir.IsEmpty() && ReplayFramesLeft > 0 && ReplayFramesHeld < 6000 && bLoading)
	{
		if (++ReplayFramesHeld % 600 == 0)
		{
			UE_LOG(LogBW1, Display, TEXT("Replay is waiting for shaders and textures"));
		}
		ReplayFramesLeft = FMath::Max(ReplayFramesLeft, 90);
		return;
	}
	if (ReplayDir.IsEmpty() || --ReplayFramesLeft != 0)
	{
		if (ReplayFramesLeft == -10)
		{
			FPlatformMisc::RequestExit(false);
		}
		return;
	}
	ScreenshotHandle = UGameViewportClient::OnScreenshotCaptured().AddWeakLambda(this,
		[this](int32 Width, int32 Height, const TArray<FColor>& Rendered)
		{
			TArray<FColor> Opaque = Rendered;
			for (FColor& C : Opaque)
			{
				C.A = 255;
			}
			FImageUtils::SaveImageByExtension(*(ReplayDir / TEXT("replay.png")),
				FImageView(Opaque.GetData(), Width, Height, EGammaSpace::sRGB));
			UGameViewportClient::OnScreenshotCaptured().Remove(ScreenshotHandle);
		});
	FScreenshotRequest::RequestScreenshot(/*bShowUI=*/false);
}
