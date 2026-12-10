using UnrealBuildTool;

public class BW1Editor : ModuleRules
{
	public BW1Editor(ReadOnlyTargetRules Target) : base(Target)
	{
		PCHUsage = PCHUsageMode.UseExplicitOrSharedPCHs;
		PrivateDependencyModuleNames.AddRange(new string[] {
			"Core", "CoreUObject", "Engine", "UnrealEd", "Json", "ImageWrapper",
			"MeshDescription", "StaticMeshDescription", "MaterialEditor",
			"Landscape", "LandscapeEditor", "AssetTools", "AssetRegistry", "EditorScriptingUtilities", "RenderCore",
			"BW1",
		});
	}
}
