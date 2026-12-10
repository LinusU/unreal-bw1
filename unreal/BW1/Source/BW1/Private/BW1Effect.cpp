#include "BW1Effect.h"

#include "Components/InstancedStaticMeshComponent.h"
#include "Components/PointLightComponent.h"
#include "Engine/StaticMesh.h"
#include "Materials/MaterialInstanceDynamic.h"

namespace
{
	// Made by the BW1Import commandlet.
	const TCHAR* MoteMaterial = TEXT("/Game/Imported/Materials/M_FxMote.M_FxMote");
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
	AddMotes(70, Color, 80.f, 110.f, 1300.f, 12.f, 4.f);

	Light = NewObject<UPointLightComponent>(this);
	Light->SetupAttachment(GetRootComponent());
	Light->SetMobility(EComponentMobility::Movable);
	Light->SetIntensityUnits(ELightUnits::Candelas);
	LightIntensity = 40.f;
	Light->SetIntensity(LightIntensity);
	Light->SetLightColor(Color);
	Light->SetAttenuationRadius(900.f);
	Light->SetCastShadows(false);
	Light->SetRelativeLocation(FVector(0.0, 0.0, 150.0));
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
