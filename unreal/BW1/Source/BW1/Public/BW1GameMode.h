// No pawn: the view comes from ABW1World's camera, which follows the game.
#pragma once

#include "CoreMinimal.h"
#include "GameFramework/GameModeBase.h"
#include "BW1GameMode.generated.h"

UCLASS()
class BW1_API ABW1GameMode : public AGameModeBase
{
	GENERATED_BODY()

public:
	ABW1GameMode();
};
