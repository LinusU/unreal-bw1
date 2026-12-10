#include "BW1ViewportClient.h"

#include "BW1World.h"

bool UBW1ViewportClient::InputKey(const FInputKeyEventArgs& EventArgs)
{
	// F12 opens the console; everything else belongs to the game.
	if (EventArgs.Key != EKeys::F12 && ABW1World::Active && ABW1World::Active->HandleKey(EventArgs.Key, EventArgs.Event))
	{
		return true;
	}
	return Super::InputKey(EventArgs);
}

void UBW1ViewportClient::PostRender(UCanvas* Canvas)
{
	// Before Super so on-screen messages and the console stay on top.
	if (ABW1World::Active)
	{
		ABW1World::Active->DrawOverlay(Canvas);
	}
	Super::PostRender(Canvas);
}
