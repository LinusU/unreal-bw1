#include "BW1World.h"

#include "HAL/IConsoleManager.h"
#include "Kismet/KismetSystemLibrary.h"

#include "Camera/CameraComponent.h"
#include "Components/InstancedStaticMeshComponent.h"
#include "Engine/Canvas.h"
#include "Engine/Engine.h"
#include "Engine/Texture2D.h"
#include "Engine/GameViewportClient.h"
#include "Engine/StaticMesh.h"
#include "Engine/World.h"
#include "GameFramework/PlayerController.h"
#include "Misc/FileHelper.h"
#include "Misc/Paths.h"
#include "Widgets/SWindow.h"

DEFINE_LOG_CATEGORY_STATIC(LogBW1, Log, All);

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
}

static FString ResolveProjectPath(const FString& Path)
{
	return FPaths::IsRelative(Path) ? FPaths::ConvertRelativePathToFull(FPaths::ProjectDir(), Path) : Path;
}

void ABW1World::BeginPlay()
{
	Super::BeginPlay();
	Active = this;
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
		FInputModeGameAndUI Mode;
		Mode.SetHideCursorDuringCapture(false);
		Mode.SetLockMouseToViewportBehavior(EMouseLockMode::DoNotLock);
		PC->SetInputMode(Mode);
	}

	FString ConfigJson;
	const FString ConfigPath = ResolveProjectPath(BridgeConfig);
	if (!FFileHelper::LoadFileToString(ConfigJson, *ConfigPath))
	{
		Error = FString::Printf(TEXT("Could not read bridge config %s (copy game/config.example.json to local/bw1.json)"), *ConfigPath);
		UE_LOG(LogBW1, Error, TEXT("%s"), *Error);
		return;
	}
	Bridge = FBW1Bridge::Start(ResolveProjectPath(BridgeLibrary), ConfigJson, Error);
	if (!Bridge)
	{
		UE_LOG(LogBW1, Error, TEXT("%s"), *Error);
	}
	// Starts on the game's own frames unless -BW1Modern; Tab switches either way.
	SetShowOriginal(bShowOriginal && !FParse::Param(FCommandLine::Get(), TEXT("BW1Modern")));
}

void ABW1World::EndPlay(const EEndPlayReason::Type Reason)
{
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

	if (Bridge)
	{
		TConstArrayView<FBW1EntityRaw> Entities;
		const EBW1Poll Poll = Bridge->Poll(Status, Entities);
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
		else if (Status.InGame && Status.Frame != LastFrame)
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
			ApplyEntities(Entities);
		}
		if (LastFrame != 0)
		{
			const float Alpha = FMath::Clamp(float((FPlatformTime::Seconds() - CameraBlendStart) / CameraBlendDuration), 0.f, 1.f);
			ApplyCamera(NextCamera, Alpha);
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

	if (GEngine && (bShowStats || !Error.IsEmpty()))
	{
		const FString Text = !Error.IsEmpty()
			? FString::Printf(TEXT("Black & White bridge: %s"), *Error)
			: FString::Printf(TEXT("B&W frame %llu  t=%.1fs  speed %.2fx  objects %u%s"), Status.Frame, Status.VirtualSeconds,
				Status.Speed, Status.EntityCount, Status.InGame ? TEXT("") : TEXT("  (loading)"));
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

UInstancedStaticMeshComponent* ABW1World::ComponentFor(int32 MeshIndex)
{
	if (TObjectPtr<UInstancedStaticMeshComponent>* Found = MeshComponents.Find(MeshIndex))
	{
		return *Found;
	}
	UStaticMesh* Mesh = Meshes.IsValidIndex(MeshIndex) ? Meshes[MeshIndex].Get() : nullptr;
	if (!Mesh)
	{
		Mesh = FallbackMesh;
	}
	if (!Mesh)
	{
		MeshComponents.Add(MeshIndex, nullptr);
		return nullptr;
	}
	UInstancedStaticMeshComponent* C = NewObject<UInstancedStaticMeshComponent>(this, *FString::Printf(TEXT("Mesh_%d"), MeshIndex));
	C->SetStaticMesh(Mesh);
	C->SetMobility(EComponentMobility::Movable);
	C->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	C->SetupAttachment(RootComponent);
	C->RegisterComponent();
	MeshComponents.Add(MeshIndex, C);
	return C;
}

void ABW1World::ApplyEntities(TConstArrayView<FBW1EntityRaw> Entities)
{
	TMap<int32, TArray<FTransform>> ByMesh;
	for (const FBW1EntityRaw& E : Entities)
	{
		const FMatrix M(
			FPlane(E.AxisX[0], E.AxisX[1], E.AxisX[2], 0.0),
			FPlane(E.AxisY[0], E.AxisY[1], E.AxisY[2], 0.0),
			FPlane(E.AxisZ[0], E.AxisZ[1], E.AxisZ[2], 0.0),
			FPlane(E.Origin[0], E.Origin[1], E.Origin[2], 1.0));
		ByMesh.FindOrAdd(E.Mesh).Add(FTransform(M));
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

void ABW1World::ForwardMouse()
{
	UGameViewportClient* VC = GetWorld()->GetGameViewport();
	if (!VC || !VC->Viewport)
	{
		return;
	}
	FVector2D Pos;
	if (!VC->GetMousePosition(Pos))
	{
		return;
	}
	const FIntPoint Size = VC->Viewport->GetSizeXY();
	if (Size.X <= 0 || Size.Y <= 0 || Pos.Equals(LastMouse, 0.5))
	{
		return;
	}
	LastMouse = Pos;
	const FBox2D Rect = GameRect(Size);
	const FVector2D Extent = Rect.GetSize();
	Bridge->MouseMove(
		FMath::Clamp(float((Pos.X - Rect.Min.X) / Extent.X), 0.f, 1.f),
		FMath::Clamp(float((Pos.Y - Rect.Min.Y) / Extent.Y), 0.f, 1.f),
		GameAspect);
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
	if (!bShowOriginal || !Canvas)
	{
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
	if (Key == EKeys::Tab)
	{
		// Ours: switches between this renderer and the game's own frames.
		if (bDown)
		{
			SetShowOriginal(!bShowOriginal);
		}
		return true;
	}
	UE_LOG(LogBW1, Verbose, TEXT("Forwarding %s %s"), *Key.ToString(), bDown ? TEXT("down") : TEXT("up"));
	if (Key == EKeys::LeftMouseButton || Key == EKeys::RightMouseButton || Key == EKeys::MiddleMouseButton)
	{
		ForwardMouse();
		Bridge->MouseButton(Key == EKeys::LeftMouseButton ? 0 : Key == EKeys::RightMouseButton ? 1 : 2, bDown);
		return true;
	}
	if (Key == EKeys::MouseScrollUp || Key == EKeys::MouseScrollDown)
	{
		if (bDown)
		{
			Bridge->Wheel(Key == EKeys::MouseScrollUp ? 120 : -120);
		}
		return true;
	}
	if (const uint32 Vk = BW1VirtualKeyFor(Key))
	{
		Bridge->Key(Vk, bDown);
		return true;
	}
	return false;
}
