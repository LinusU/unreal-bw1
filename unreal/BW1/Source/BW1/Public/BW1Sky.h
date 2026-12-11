// The sky over the island at the game's time of day: sun, moon and stars, the air
// that colours them, clouds and haze.
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "BW1Bridge.h"
#include "BW1Sky.generated.h"

class UDirectionalLightComponent;
class UExponentialHeightFogComponent;
class UMaterialInstanceDynamic;
class UMaterialInterface;
class UMaterialParameterCollection;
class USkyAtmosphereComponent;
class USkyLightComponent;
class UStaticMeshComponent;
class UVolumetricCloudComponent;

UCLASS(Config = Game)
class BW1_API ABW1Sky : public AActor
{
	GENERATED_BODY()

public:
	ABW1Sky();

	UPROPERTY(VisibleAnywhere, Category = "Black & White")
	TObjectPtr<UDirectionalLightComponent> Sun;

	UPROPERTY(VisibleAnywhere, Category = "Black & White")
	TObjectPtr<UDirectionalLightComponent> Moon;

	UPROPERTY(VisibleAnywhere, Category = "Black & White")
	TObjectPtr<USkyAtmosphereComponent> Air;

	UPROPERTY(VisibleAnywhere, Category = "Black & White")
	TObjectPtr<USkyLightComponent> SkyLight;

	/** Its height is the actor's: put the actor at sea level. */
	UPROPERTY(VisibleAnywhere, Category = "Black & White")
	TObjectPtr<UExponentialHeightFogComponent> Haze;

	UPROPERTY(VisibleAnywhere, Category = "Black & White")
	TObjectPtr<UVolumetricCloudComponent> Clouds;

	/** A ball around everything, on which the air's light, the moon and the stars are drawn. */
	UPROPERTY(VisibleAnywhere, Category = "Black & White")
	TObjectPtr<UStaticMeshComponent> Dome;

	/** What the dome is drawn with (made by the BW1Import commandlet). */
	UPROPERTY(EditAnywhere, Category = "Black & White")
	TObjectPtr<UMaterialInterface> DomeMaterial;

	/** How high the sun stands at noon, in degrees. */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Sun")
	float NoonElevation = 52.f;

	/** Where the noon sun stands, as a compass bearing in degrees from Unreal's +X
	 * towards +Y. The game's sun keeps to 225 all day (LH3DSky, 0xFA2710). */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Sun")
	float NoonBearing = 225.f;

	/** How far round from there the sun rises and sets, in degrees: the game's only
	 * rises and sinks. */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Sun")
	float BearingSwing = 0.f;

	/** The noon sun's light. */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Light")
	float SunLight = 9.f;

	/** A full moon's light when it is high. */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Light")
	float MoonLight = 0.3f;

	/** Multiplier on what the sky itself gives. */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Light")
	float SkyLightScale = 1.8f;

	/**
	 * That again while the sun is on the horizon, when most of the land is in shadow
	 * and would otherwise go black against the bright sky.
	 */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Light")
	float DuskFill = 3.2f;

	/** And at night, so that moonlight is soft and its shadows are not black. */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Light")
	float NightFill = 3.f;

	/**
	 * Stops of exposure added over the day's, as an eye opens to less light: when the
	 * game's sky turns from day, with the sun on the horizon, in the twilight after
	 * it, and at night. The game lights its whole day alike, so flat ground under a
	 * low sun, which gets little of its light, is still to look as bright.
	 */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Light")
	float GoldenExposure = 2.f;

	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Light")
	float DuskExposure = 1.3f;

	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Light")
	float TwilightExposure = 4.8f;

	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Light")
	float NightExposure = 3.2f;

	/** Haze density by day, and at dusk and dawn, when mist gathers. */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Haze")
	float DayHaze = 0.004f;

	UPROPERTY(EditAnywhere, Config, Category = "Black & White|Haze")
	float DuskHaze = 0.009f;

	/**
	 * Show this hour (0 to 24) whatever the game says; below zero follows the game.
	 * `-BW1Hour=` on the command line sets it.
	 */
	UPROPERTY(EditAnywhere, Config, Category = "Black & White")
	float FixedHour = -1.f;

	/** The game's time. `bAtOnce` jumps there; otherwise the sky turns to it smoothly. */
	void SetTime(const FBW1SkyRaw& Time, bool bAtOnce);

	/** The time shown now. */
	const FBW1SkyRaw& GetTime() const { return Shown; }

	/** Stops of exposure the picture needs at this time, over what it has by day. */
	float GetExposure() const { return Exposure; }

	/** The sun's height in degrees at a time: below zero it is under the horizon. */
	static float SunElevation(const FBW1SkyRaw& Time, float Noon);

	virtual void OnConstruction(const FTransform& Transform) override;

	/**
	 * What the sky tells materials, made by the import: the direction to the light
	 * that casts the shadows, which a material cannot ask for while a shadow is drawn.
	 */
	static const TCHAR* const ParametersPath;
	static const FName ShadowLightParameter;

protected:
	virtual void BeginPlay() override;
	virtual void Tick(float DeltaSeconds) override;

private:
	void Apply();

	/** Noon, with the times the game starts from. */
	FBW1SkyRaw Target = { 12.f, 3.5f, 7.5f, 8.f, 8.5f, 1.f };
	FBW1SkyRaw Shown = { 12.f, 3.5f, 7.5f, 8.f, 8.5f, 1.f };
	float Exposure = 0.f;
	/** The game has given a time. */
	bool bFollowing = false;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialInstanceDynamic> DomeInstance;

	UPROPERTY(Transient)
	TObjectPtr<UMaterialParameterCollection> Parameters;
};
