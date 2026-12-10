// Builds the Unreal assets and the map from the files `bw1 export-land` and
// `bw1 export-meshes` write. Everything goes under /Game/Imported and /Game/Maps,
// which are derived from the user's copy of the game and never committed.
//
//   UnrealEditor-Cmd BW1.uproject -run=BW1Import -Export=<dir> [-Land=land1] [-Meshes=meshes]
#pragma once

#include "Commandlets/Commandlet.h"
#include "BW1ImportCommandlet.generated.h"

UCLASS()
class UBW1ImportCommandlet : public UCommandlet
{
	GENERATED_BODY()

public:
	UBW1ImportCommandlet();
	virtual int32 Main(const FString& Params) override;
};
