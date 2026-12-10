// Sends every key and mouse button to the running game before Unreal sees it.
#pragma once

#include "CoreMinimal.h"
#include "Engine/GameViewportClient.h"
#include "BW1ViewportClient.generated.h"

UCLASS()
class BW1_API UBW1ViewportClient : public UGameViewportClient
{
	GENERATED_BODY()

public:
	virtual bool InputKey(const FInputKeyEventArgs& EventArgs) override;
	virtual void PostRender(UCanvas* Canvas) override;
};
