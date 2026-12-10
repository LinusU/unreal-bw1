using UnrealBuildTool;

public class BW1EditorTarget : TargetRules
{
	public BW1EditorTarget(TargetInfo Target) : base(Target)
	{
		Type = TargetType.Editor;
		DefaultBuildSettings = BuildSettingsVersion.Latest;
		IncludeOrderVersion = EngineIncludeOrderVersion.Latest;
		ExtraModuleNames.AddRange(new string[] { "BW1", "BW1Editor" });
	}
}
