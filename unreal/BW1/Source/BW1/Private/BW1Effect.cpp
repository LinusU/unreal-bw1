#include "BW1Effect.h"

#include "Components/InstancedStaticMeshComponent.h"
#include "Components/PointLightComponent.h"
#include "Engine/StaticMesh.h"
#include "Materials/MaterialInstanceDynamic.h"

namespace
{
	// Made by the BW1Import commandlet.
	const TCHAR* MoteMaterial = TEXT("/Game/Imported/Materials/M_FxMote.M_FxMote");
	const TCHAR* BeamMaterial = TEXT("/Game/Imported/Materials/M_FxBeam.M_FxBeam");
	const TCHAR* CylinderMesh = TEXT("/Engine/BasicShapes/Cylinder.Cylinder");
	const TCHAR* SphereMesh = TEXT("/Engine/BasicShapes/Sphere.Sphere");
	/** The engine's basic shapes are 100 cm across. */
	constexpr float ShapeSize = 100.f;
}

ABW1Effect::ABW1Effect()
{
	PrimaryActorTick.bCanEverTick = true;
	SetRootComponent(CreateDefaultSubobject<USceneComponent>(TEXT("Root")));
}

void ABW1Effect::Setup(EBW1Effect InKind, const FLinearColor& Color)
{
	Kind = InKind;
	if (Kind == EBW1Effect::Sparkle)
	{
		AddMotes(70, Color, 80.f, 110.f, 1300.f, 12.f, 4.f);
		AddLight(Color, 40.f, 900.f, 150.f, 1.f);
		return;
	}
	constexpr float Length = 120000.f;
	// A thin hot core inside a wide, faint halo, with sparks winding up around both.
	AddShaft(Color, 130.f, Length, 9.f, 6.f);
	AddShaft(Color, 600.f, Length, 1.1f, 2.5f);
	AddMotes(220, Color, 0.f, 750.f, 9000.f, 28.f, 7.f);
	AddLight(Color, 1300.f, 5000.f, 500.f, 6.f);
}

void ABW1Effect::AddShaft(const FLinearColor& Color, float Radius, float Length, float Intensity, float Sharpness)
{
	UStaticMesh* Cylinder = LoadObject<UStaticMesh>(nullptr, CylinderMesh);
	UMaterialInterface* Material = LoadObject<UMaterialInterface>(nullptr, BeamMaterial);
	if (!Cylinder || !Material)
	{
		return;
	}
	UStaticMeshComponent* Shaft = NewObject<UStaticMeshComponent>(this);
	Shaft->SetupAttachment(GetRootComponent());
	Shaft->SetMobility(EComponentMobility::Movable);
	Shaft->SetStaticMesh(Cylinder);
	Shaft->SetCastShadow(false);
	Shaft->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Shaft->SetRelativeLocation(FVector(0.0, 0.0, Length * 0.5));
	Shaft->SetRelativeScale3D(FVector(Radius * 2.f / ShapeSize, Radius * 2.f / ShapeSize, Length / ShapeSize));
	UMaterialInstanceDynamic* Instance = UMaterialInstanceDynamic::Create(Material, Shaft);
	Instance->SetVectorParameterValue(TEXT("Color"), Color);
	Instance->SetScalarParameterValue(TEXT("Intensity"), Intensity);
	Instance->SetScalarParameterValue(TEXT("Sharpness"), Sharpness);
	Instance->SetScalarParameterValue(TEXT("Length"), Length);
	Instance->SetScalarParameterValue(TEXT("Base"), float(GetActorLocation().Z));
	Shaft->SetMaterial(0, Instance);
	Shaft->RegisterComponent();
}

void ABW1Effect::AddLight(const FLinearColor& Color, float Candelas, float Radius, float Z, float Haze)
{
	Light = NewObject<UPointLightComponent>(this);
	Light->SetupAttachment(GetRootComponent());
	Light->SetMobility(EComponentMobility::Movable);
	Light->SetIntensityUnits(ELightUnits::Candelas);
	LightIntensity = Candelas;
	Light->SetIntensity(Candelas);
	Light->SetLightColor(Color);
	Light->SetAttenuationRadius(Radius);
	Light->SetCastShadows(false);
	// How strongly the light shows in the haze around it.
	Light->SetVolumetricScatteringIntensity(Haze);
	Light->SetRelativeLocation(FVector(0.0, 0.0, Z));
	Light->RegisterComponent();
}

void ABW1Effect::AddMotes(int32 Count, const FLinearColor& Color, float Base, float Radius, float Height, float Size, float Period)
{
	UStaticMesh* Sphere = LoadObject<UStaticMesh>(nullptr, SphereMesh);
	UMaterialInterface* Material = LoadObject<UMaterialInterface>(nullptr, MoteMaterial);
	if (!Sphere || !Material)
	{
		return;
	}
	UInstancedStaticMeshComponent* Motes = NewObject<UInstancedStaticMeshComponent>(this);
	Motes->SetupAttachment(GetRootComponent());
	Motes->SetMobility(EComponentMobility::Movable);
	Motes->SetStaticMesh(Sphere);
	Motes->SetCastShadow(false);
	Motes->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	UMaterialInstanceDynamic* Instance = UMaterialInstanceDynamic::Create(Material, Motes);
	Instance->SetVectorParameterValue(TEXT("Color"), Color);
	Instance->SetScalarParameterValue(TEXT("Radius"), Radius);
	Instance->SetScalarParameterValue(TEXT("Height"), Height);
	Instance->SetScalarParameterValue(TEXT("Period"), Period);
	Motes->SetMaterial(0, Instance);
	Motes->NumCustomDataFloats = 3;
	// The material moves the motes far outside the bounds of the instances.
	Motes->SetBoundsScale(FMath::Max(Radius, Height) * 4.f / Size);
	Motes->RegisterComponent();

	FRandomStream Random(GetUniqueID());
	for (int32 i = 0; i < Count; ++i)
	{
		const float Scale = Size * Random.FRandRange(0.5f, 1.4f) / ShapeSize;
		const int32 Index = Motes->AddInstance(FTransform(FQuat::Identity, FVector(0.0, 0.0, Base), FVector(Scale)));
		// When in its life it starts, where around the column, and how far out.
		const float Data[3] = { (i + Random.FRand()) / Count, Random.FRand(), FMath::Sqrt(Random.FRand()) };
		Motes->SetCustomData(Index, MakeArrayView(Data, 3), true);
	}
}

void ABW1Effect::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	if (Light)
	{
		const double T = GetWorld()->GetTimeSeconds();
		Light->SetIntensity(LightIntensity * float(1.0 + 0.25 * FMath::Sin(T * 2.3) + 0.1 * FMath::Sin(T * 7.1)));
	}
}
