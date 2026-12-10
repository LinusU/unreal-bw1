// The game's glows and beams, rebuilt with modern effects rather than copied: additive
// materials that animate themselves on the GPU, and real lights for bloom and haze.
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/Actor.h"
#include "BW1Effect.generated.h"

class UInstancedStaticMeshComponent;
class UPointLightComponent;

UENUM()
enum class EBW1Effect : uint8
{
	/** Motes drifting up from a quest scroll. */
	Sparkle,
	/** A temple's pillar of light, in its god's colour, reaching into the sky. */
	Beam,
};

UCLASS()
class BW1_API ABW1Effect : public AActor
{
	GENERATED_BODY()

public:
	ABW1Effect();

	/** Build the effect's parts. Call once, right after spawning. */
	void Setup(EBW1Effect InKind, const FLinearColor& Color);

	virtual void Tick(float DeltaSeconds) override;

	EBW1Effect GetKind() const { return Kind; }

private:
	/** Motes that spiral up from `Base` and fade out, `Height` above it. */
	void AddMotes(int32 Count, const FLinearColor& Color, float Base, float Radius, float Height, float Size, float Period);
	/** An upright, soft-edged cylinder of flowing light. */
	void AddShaft(const FLinearColor& Color, float Radius, float Length, float Intensity, float Sharpness);
	void AddLight(const FLinearColor& Color, float Candelas, float Radius, float Z, float Haze);

	UPROPERTY(Transient)
	TObjectPtr<UPointLightComponent> Light;

	EBW1Effect Kind = EBW1Effect::Sparkle;
	float LightIntensity = 0.f;
};
