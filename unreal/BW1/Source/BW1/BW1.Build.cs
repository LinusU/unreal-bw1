using UnrealBuildTool;

public class BW1 : ModuleRules
{
	public BW1(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		PublicDependencyModuleNames.AddRange(new string[] { "Core", "CoreUObject", "Engine", "ImageCore", "InputCore", "Landscape", "Slate", "SlateCore", "Json" });
	}
}
