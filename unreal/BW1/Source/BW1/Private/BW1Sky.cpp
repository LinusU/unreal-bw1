#include "BW1Sky.h"

#include "Components/DirectionalLightComponent.h"
#include "Components/ExponentialHeightFogComponent.h"
#include "Components/SkyAtmosphereComponent.h"
#include "Components/SkyLightComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Components/VolumetricCloudComponent.h"
#include "Engine/StaticMesh.h"
#include "Materials/MaterialInstanceDynamic.h"
#include "Materials/MaterialParameterCollection.h"
#include "Materials/MaterialParameterCollectionInstance.h"
#include "Misc/CommandLine.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "UObject/ConstructorHelpers.h"

const TCHAR* const ABW1Sky::ParametersPath = TEXT("/Game/Imported/Materials/MPC_Sky");
const FName ABW1Sky::ShadowLightParameter = TEXT("ShadowLight");

/** The sun's height in degrees at the turns of the game's day. */
namespace SunAt
{
	constexpr float Midnight = -32.f;
	/** The game's sky is fully night until here. */
	constexpr float NightEnd = -14.f;
	/** The game's dusk sky, from start to end: a red sun low over the horizon (the
	 * intro's sunset is just inside it). */
	constexpr float DuskStart = 1.5f;
	constexpr float DuskEnd = 5.f;
	/** The game's sky is fully day from here: high enough that the land is lit all over. */
	constexpr float DayStart = 20.f;
	/** Game hours after that until the sun is as high as at noon. The game lights its
	 * whole day alike, so ours must not linger in the long shadows of morning. */
	constexpr float Climb = 3.f;
}

ABW1Sky::ABW1Sky()
{
	PrimaryActorTick.bCanEverTick = true;
	RootComponent = CreateDefaultSubobject<USceneComponent>(TEXT("Root"));

	Sun = CreateDefaultSubobject<UDirectionalLightComponent>(TEXT("Sun"));
	Sun->SetupAttachment(RootComponent);
	Sun->SetMobility(EComponentMobility::Movable);
	Sun->SetAtmosphereSunLight(true);
	Sun->SetAtmosphereSunLightIndex(0);
	Sun->Intensity = SunLight;
	// Wider than the real sun: softer shadow edges, and a disc that shows at this scale.
	Sun->LightSourceAngle = 1.f;
	Sun->DynamicShadowDistanceMovableLight = 40000.f;
	Sun->bCastCloudShadows = true;
	Sun->CloudShadowStrength = 0.6f;
	Sun->bCastShadowsOnClouds = true;
	Sun->VolumetricScatteringIntensity = 1.5f;

	Moon = CreateDefaultSubobject<UDirectionalLightComponent>(TEXT("Moon"));
	Moon->SetupAttachment(RootComponent);
	Moon->SetMobility(EComponentMobility::Movable);
	Moon->SetAtmosphereSunLight(true);
	Moon->SetAtmosphereSunLightIndex(1);
	Moon->Intensity = 0.f;
	Moon->LightColor = FLinearColor(0.55f, 0.72f, 1.f).ToFColor(true);
	Moon->LightSourceAngle = 3.f;
	Moon->DynamicShadowDistanceMovableLight = 40000.f;
	Moon->VolumetricScatteringIntensity = 1.5f;

	Air = CreateDefaultSubobject<USkyAtmosphereComponent>(TEXT("Air"));
	Air->SetupAttachment(RootComponent);
	// The island is a few kilometres across: thicken the air so that its far side
	// still stands back from the near one.
	Air->AerialPespectiveViewDistanceScale = 5.f;
	Air->MieScatteringScale = 0.006f;
	// Light that grazes the ground would arrive almost black: stop the dimming here.
	Air->TransmittanceMinLightElevationAngle = 4.f;

	SkyLight = CreateDefaultSubobject<USkyLightComponent>(TEXT("SkyLight"));
	SkyLight->SetupAttachment(RootComponent);
	SkyLight->SetMobility(EComponentMobility::Movable);
	SkyLight->bRealTimeCapture = true;
	SkyLight->Intensity = SkyLightScale;

	Haze = CreateDefaultSubobject<UExponentialHeightFogComponent>(TEXT("Haze"));
	Haze->SetupAttachment(RootComponent);
	Haze->FogDensity = DayHaze;
	// Its colour is left black, so that it takes the air's.
	Haze->bEnableVolumetricFog = true;
	Haze->VolumetricFogDistance = 30000.f;
	// Mostly forwards: shafts of light show when looking towards the sun.
	Haze->VolumetricFogScatteringDistribution = 0.6f;

	Clouds = CreateDefaultSubobject<UVolumetricCloudComponent>(TEXT("Clouds"));
	Clouds->SetupAttachment(RootComponent);

	Dome = CreateDefaultSubobject<UStaticMeshComponent>(TEXT("Dome"));
	Dome->SetupAttachment(RootComponent);
	static ConstructorHelpers::FObjectFinder<UStaticMesh> Ball(TEXT("/Engine/BasicShapes/Sphere.Sphere"));
	Dome->SetStaticMesh(Ball.Object);
	// A metre across as it comes: 300 km, far outside the sea.
	Dome->SetRelativeScale3D(FVector(300000.0));
	Dome->SetCollisionEnabled(ECollisionEnabled::NoCollision);
	Dome->SetCastShadow(false);
	Dome->bAffectDynamicIndirectLighting = false;
	Dome->bAffectDistanceFieldLighting = false;
	Dome->bVisibleInRayTracing = false;
}

float ABW1Sky::SunElevation(const FBW1SkyRaw& Time, float Noon)
{
	// The game's day is the same on both sides of noon.
	const float T = Time.Hour > 12.f ? 24.f - Time.Hour : Time.Hour;
	auto Between = [T](float From, float To, float Low, float High)
	{
		return FMath::Lerp(Low, High, To > From ? (T - From) / (To - From) : 1.f);
	};
	if (T < Time.Night)
	{
		return Between(0.f, Time.Night, SunAt::Midnight, SunAt::NightEnd);
	}
	if (T < Time.DuskStart)
	{
		return Between(Time.Night, Time.DuskStart, SunAt::NightEnd, SunAt::DuskStart);
	}
	if (T < Time.DuskEnd)
	{
		return Between(Time.DuskStart, Time.DuskEnd, SunAt::DuskStart, SunAt::DuskEnd);
	}
	if (T < Time.Day)
	{
		return Between(Time.DuskEnd, Time.Day, SunAt::DuskEnd, SunAt::DayStart);
	}
	// Quickly up in the morning, then slowly over the top.
	return FMath::Lerp(SunAt::DayStart, Noon, FMath::Sin(FMath::Min((T - Time.Day) / SunAt::Climb, 1.f) * UE_HALF_PI));
}

void ABW1Sky::SetTime(const FBW1SkyRaw& Time, bool bAtOnce)
{
	if (!bFollowing && !bAtOnce)
	{
		bFollowing = true;
		UE_LOG(LogTemp, Display, TEXT("BW1Sky: following the game from hour %.2f (night until %.2f, dusk %.2f to %.2f, day from %.2f, moon %.2f)"),
			Time.Hour, Time.Night, Time.DuskStart, Time.DuskEnd, Time.Day, Time.Moon);
	}
	Target = Time;
	if (FixedHour >= 0.f)
	{
		Target.Hour = FMath::Fmod(FixedHour, 24.f);
	}
	if (bAtOnce)
	{
		Shown = Target;
		Apply();
	}
}

void ABW1Sky::OnConstruction(const FTransform& Transform)
{
	Super::OnConstruction(Transform);
	Dome->SetMaterial(0, DomeMaterial);
	Apply();
}

void ABW1Sky::BeginPlay()
{
	Super::BeginPlay();
	FParse::Value(FCommandLine::Get(), TEXT("BW1Hour="), FixedHour);
	if (DomeMaterial)
	{
		DomeInstance = UMaterialInstanceDynamic::Create(DomeMaterial, this);
		Dome->SetMaterial(0, DomeInstance);
	}
	// An import from before the trees had their own material has none.
	if (FPackageName::DoesPackageExist(ParametersPath))
	{
		Parameters = LoadObject<UMaterialParameterCollection>(nullptr, ParametersPath);
	}
	SetTime(Target, /*bAtOnce=*/true);
}

void ABW1Sky::Tick(float DeltaSeconds)
{
	Super::Tick(DeltaSeconds);
	// The shorter way round the clock.
	const float Way = FMath::Fmod(Target.Hour - Shown.Hour + 36.f, 24.f) - 12.f;
	if (FMath::IsNearlyZero(Way, 1e-5f))
	{
		return;
	}
	const float Hour = Shown.Hour + Way * (1.f - FMath::Exp(-4.f * DeltaSeconds));
	Shown = Target;
	Shown.Hour = FMath::Fmod(Hour + 24.f, 24.f);
	Apply();
}

/** The direction to a point of the sky at this height and compass bearing, both in degrees. */
static FVector Towards(float Elevation, float Bearing)
{
	float SinE, CosE, SinB, CosB;
	FMath::SinCos(&SinE, &CosE, FMath::DegreesToRadians(Elevation));
	FMath::SinCos(&SinB, &CosB, FMath::DegreesToRadians(Bearing));
	return FVector(CosE * CosB, CosE * SinB, SinE);
}

/** Turn a light to shine from a point of the sky, unless it all but does already. */
static void ShineFrom(UDirectionalLightComponent* Light, const FVector& From, float Elevation)
{
	// Every turn redraws the light's whole shadow. A low sun's shadows are long and
	// show the smallest turn; a high sun's do not, so it turns in coarser steps.
	const float Step = 0.03f * FMath::Clamp(4.f * FMath::Sin(FMath::DegreesToRadians(FMath::Abs(Elevation))), 0.1f, 1.f);
	const FVector Now = -Light->GetForwardVector();
	if (FMath::RadiansToDegrees(FMath::Acos(FMath::Clamp(Now | From, -1.0, 1.0))) > Step)
	{
		Light->SetWorldRotation((-From).Rotation());
	}
}

void ABW1Sky::Apply()
{
	const float Elevation = SunElevation(Shown, NoonElevation);
	const float Bearing = NoonBearing + BearingSwing * (Shown.Hour - 12.f) / 12.f;
	ShineFrom(Sun, Towards(Elevation, Bearing), Elevation);
	// The air reddens and dims the sun as it sinks. Once it has set it must not light
	// the ground from below, yet the sky's afterglow and the lit undersides of the
	// clouds are this light's too. So the light goes almost out, and the sky and the
	// clouds are given back what it lost.
	const float SunUp = FMath::SmoothStep(-1.5f, 1.f, Elevation);
	const float Glow = FMath::SmoothStep(-9.f, -1.f, Elevation);
	const float Lit = FMath::Max(SunUp, FMath::Min(0.02f, Glow));
	const float Afterglow = Lit > 0.f ? Glow / Lit : 1.f;
	Sun->SetIntensity(SunLight * Lit);
	// The game colours its light and its sky by the time of day, as well as ours does.
	const FLinearColor LightTint(Shown.LightTint[0], Shown.LightTint[1], Shown.LightTint[2]);
	const FLinearColor SkyTint(Shown.SkyTint[0], Shown.SkyTint[1], Shown.SkyTint[2]);
	if (!Sun->GetLightColor().Equals(LightTint, 1e-3f))
	{
		Sun->SetLightColor(LightTint, /*bSRGB=*/false);
	}
	const FLinearColor Given = SkyTint * Afterglow;
	if (!Air->SkyAndAerialPerspectiveLuminanceFactor.Equals(Given, 1e-3f))
	{
		Air->SetSkyAndAerialPerspectiveLuminanceFactor(Given);
		// The clouds lose the light sooner than the sky does.
		Sun->CloudScatteredLuminanceScale = Given * Glow;
		Sun->MarkRenderStateDirty();
	}

	// The moon is up while the sun is down, and crosses the other side of the sky:
	// opposite the noon sun at midnight.
	const float MoonElevation = FMath::Clamp(-3.f * Elevation - 4.f, -20.f, 55.f);
	const float FromMidnight = FMath::Fmod(Shown.Hour + 12.f, 24.f) - 12.f;
	const FVector ToMoon = Towards(MoonElevation, NoonBearing + 180.f + 2.f * BearingSwing * FromMidnight / 12.f);
	ShineFrom(Moon, ToMoon, MoonElevation);
	// It takes over as the afterglow fades. What the sky is given back would brighten
	// the moon's share of it too, so the moon gives that much less meanwhile.
	const float MoonUp = FMath::SmoothStep(0.f, 10.f, MoonElevation) * (1.f - Glow) / Afterglow;
	Moon->SetIntensity(MoonLight * MoonUp * FMath::Lerp(0.35f, 1.f, Shown.Moon));

	const float Night = 1.f - FMath::SmoothStep(SunAt::NightEnd, SunAt::DuskStart, Elevation);
	// From one named height of the sun to the next.
	const TPair<float, float> Stops[] = {
		{ SunAt::NightEnd, NightExposure }, { -6.f, TwilightExposure }, { 0.f, DuskExposure }, { SunAt::DuskEnd, DuskExposure }, { SunAt::DayStart, GoldenExposure }, { 45.f, 0.f } };
	Exposure = Stops[0].Value;
	for (int32 i = 1; i < UE_ARRAY_COUNT(Stops); ++i)
	{
		if (Elevation > Stops[i - 1].Key)
		{
			Exposure = FMath::Lerp(Stops[i - 1].Value, Stops[i].Value, FMath::Min((Elevation - Stops[i - 1].Key) / (Stops[i].Key - Stops[i - 1].Key), 1.f));
		}
	}

	// Mist gathers while the sun is near the horizon, either side of it.
	const float Mist = 1.f - FMath::SmoothStep(4.f, 20.f, FMath::Abs(Elevation));
	Haze->SetFogDensity(FMath::Lerp(DayHaze, DuskHaze, Mist));
	const float Fill = Elevation > 0.f
		? FMath::Lerp(DuskFill, 1.f, FMath::SmoothStep(3.f, 14.f, Elevation))
		: FMath::Lerp(DuskFill, NightFill, FMath::SmoothStep(3.f, 12.f, -Elevation));
	SkyLight->SetIntensity(SkyLightScale * Fill);

	// The sun casts the shadows while it is up, then the moon.
	UMaterialParameterCollectionInstance* Told = Parameters && GetWorld() ? GetWorld()->GetParameterCollectionInstance(Parameters) : nullptr;
	if (Told)
	{
		const FVector ToLight = -(Elevation > 0.f ? Sun : Moon)->GetForwardVector();
		Told->SetVectorParameterValue(ShadowLightParameter, FLinearColor(FVector3f(ToLight)));
	}

	if (DomeInstance)
	{
		DomeInstance->SetVectorParameterValue(TEXT("MoonDirection"), FLinearColor(FVector3f(ToMoon)));
		DomeInstance->SetScalarParameterValue(TEXT("MoonLit"), Shown.Moon);
		// The moon shows from dusk on, pale at first.
		DomeInstance->SetScalarParameterValue(TEXT("MoonGlow"), FMath::SmoothStep(-4.f, 4.f, MoonElevation) * FMath::Lerp(0.25f, 1.f, Night));
		DomeInstance->SetScalarParameterValue(TEXT("Stars"), 1.f - FMath::SmoothStep(-12.f, -4.f, Elevation));
	}
}
