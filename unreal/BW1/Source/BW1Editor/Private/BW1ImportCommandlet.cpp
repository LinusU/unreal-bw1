#include "BW1ImportCommandlet.h"

#include "BW1World.h"
#include "Components/DirectionalLightComponent.h"
#include "Components/ExponentialHeightFogComponent.h"
#include "Components/SkyAtmosphereComponent.h"
#include "Components/SkyLightComponent.h"
#include "Components/StaticMeshComponent.h"
#include "Components/VolumetricCloudComponent.h"
#include "Dom/JsonObject.h"
#include "Editor.h"
#include "Engine/DirectionalLight.h"
#include "Engine/ExponentialHeightFog.h"
#include "Engine/PostProcessVolume.h"
#include "Engine/SkyLight.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/Texture2D.h"
#include "FileHelpers.h"
#include "IImageWrapper.h"
#include "IImageWrapperModule.h"
#include "Landscape.h"
#include "LandscapeEditorSubsystem.h"
#include "LandscapeLayerInfoObject.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionCameraPositionWS.h"
#include "Materials/MaterialExpressionCameraVectorWS.h"
#include "Materials/MaterialExpressionPerInstanceCustomData.h"
#include "Materials/MaterialExpressionPixelNormalWS.h"
#include "Materials/MaterialExpressionVertexInterpolator.h"
#include "Materials/MaterialExpressionPixelDepth.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionSingleLayerWaterMaterialOutput.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionTextureObjectParameter.h"
#include "Materials/MaterialExpressionTime.h"
#include "Materials/MaterialExpressionTransformPosition.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialExpressionWorldPosition.h"
#include "Materials/MaterialExpressionLandscapeLayerBlend.h"
#include "Materials/MaterialExpressionLandscapeLayerCoords.h"
#include "Materials/MaterialInstanceConstant.h"
#include "MeshDescription.h"
#include "Misc/FileHelper.h"
#include "RenderingThread.h"
#include "Misc/PackageName.h"
#include "Misc/Paths.h"
#include "Modules/ModuleManager.h"
#include "Serialization/JsonReader.h"
#include "Serialization/JsonSerializer.h"
#include "StaticMeshAttributes.h"
#include "UObject/Package.h"
#include "UObject/SavePackage.h"

DEFINE_LOG_CATEGORY_STATIC(LogBW1Import, Log, All);

namespace BW1Import
{
	const TCHAR* Root = TEXT("/Game/Imported");

	bool Save(UObject* Asset)
	{
		UPackage* Package = Asset->GetOutermost();
		Package->MarkPackageDirty();
		const FString File = FPackageName::LongPackageNameToFilename(Package->GetName(), FPackageName::GetAssetPackageExtension());
		FSavePackageArgs Args;
		Args.TopLevelFlags = RF_Public | RF_Standalone;
		Args.SaveFlags = SAVE_NoError;
		const bool bOk = UPackage::SavePackage(Package, Asset, *File, Args);
		if (!bOk)
		{
			UE_LOG(LogBW1Import, Error, TEXT("Failed to save %s"), *Package->GetName());
		}
		return bOk;
	}

	template <typename T>
	T* NewAsset(const FString& PackagePath, const FString& Name)
	{
		UPackage* Package = CreatePackage(*(PackagePath / Name));
		Package->FullyLoad();
		return NewObject<T>(Package, *Name, RF_Public | RF_Standalone);
	}

	TSharedPtr<FJsonValue> LoadJson(const FString& Path)
	{
		FString Text;
		if (!FFileHelper::LoadFileToString(Text, *Path))
		{
			UE_LOG(LogBW1Import, Error, TEXT("Cannot read %s"), *Path);
			return nullptr;
		}
		TSharedPtr<FJsonValue> Value;
		const TSharedRef<TJsonReader<>> Reader = TJsonReaderFactory<>::Create(Text);
		if (!FJsonSerializer::Deserialize(Reader, Value) || !Value.IsValid())
		{
			UE_LOG(LogBW1Import, Error, TEXT("Bad JSON in %s"), *Path);
			return nullptr;
		}
		return Value;
	}

	/** Import a PNG as a texture asset. */
	UTexture2D* ImportTexture(const FString& File, const FString& PackagePath, const FString& Name, bool bSRGB)
	{
		TArray<uint8> Compressed;
		if (!FFileHelper::LoadFileToArray(Compressed, *File))
		{
			UE_LOG(LogBW1Import, Error, TEXT("Cannot read %s"), *File);
			return nullptr;
		}
		IImageWrapperModule& Images = FModuleManager::LoadModuleChecked<IImageWrapperModule>(TEXT("ImageWrapper"));
		TSharedPtr<IImageWrapper> Png = Images.CreateImageWrapper(EImageFormat::PNG);
		TArray<uint8> Bgra;
		if (!Png || !Png->SetCompressed(Compressed.GetData(), Compressed.Num()) || !Png->GetRaw(ERGBFormat::BGRA, 8, Bgra))
		{
			UE_LOG(LogBW1Import, Error, TEXT("Cannot decode %s"), *File);
			return nullptr;
		}
		UTexture2D* Tex = NewAsset<UTexture2D>(PackagePath, Name);
		Tex->Source.Init(Png->GetWidth(), Png->GetHeight(), 1, 1, TSF_BGRA8, Bgra.GetData());
		Tex->SRGB = bSRGB;
		Tex->CompressionSettings = TC_Default;
		Tex->LODGroup = TEXTUREGROUP_World;
		Tex->PostEditChange();
		Save(Tex);
		return Tex;
	}

	template <typename T>
	T* Expr(UMaterial* M, int32 X, int32 Y)
	{
		return Cast<T>(UMaterialEditingLibrary::CreateMaterialExpression(M, T::StaticClass(), X, Y));
	}

	UMaterialExpressionCustom* Custom(UMaterial* M, int32 X, int32 Y, const FString& Code, ECustomMaterialOutputType Out, TArray<FString> Inputs)
	{
		UMaterialExpressionCustom* C = Expr<UMaterialExpressionCustom>(M, X, Y);
		C->Code = Code;
		C->OutputType = Out;
		C->Inputs.Reset();
		for (const FString& In : Inputs)
		{
			C->Inputs.AddDefaulted_GetRef().InputName = *In;
		}
		return C;
	}

	enum class EObjectBlend { Opaque, Masked, Translucent, Additive };

	/** The island's heights in cm, for materials that follow the terrain. */
	struct FHeights
	{
		UTexture2D* Texture = nullptr;
		/** Vertices per side and the distance between them. */
		int32 Size = 0;
		float Spacing = 0.f;
	};

	FHeights ImportHeights(const FString& File, const FString& PackagePath, int32 Size, float Spacing, float ScaleZ)
	{
		TArray<uint8> Raw;
		if (!FFileHelper::LoadFileToArray(Raw, *File) || Raw.Num() != Size * Size * 2)
		{
			UE_LOG(LogBW1Import, Error, TEXT("Bad heightmap %s"), *File);
			return {};
		}
		const uint16* Values = reinterpret_cast<const uint16*>(Raw.GetData());
		TArray<float> Cm;
		Cm.SetNumUninitialized(Size * Size);
		for (int32 i = 0; i < Cm.Num(); ++i)
		{
			Cm[i] = (int32(Values[i]) - 32768) * ScaleZ / 128.f;
		}
		UTexture2D* Tex = NewAsset<UTexture2D>(PackagePath, TEXT("T_Height"));
		Tex->Source.Init(Size, Size, 1, 1, TSF_R32F, reinterpret_cast<const uint8*>(Cm.GetData()));
		Tex->SRGB = false;
		Tex->CompressionSettings = TC_SingleFloat;
		Tex->MipGenSettings = TMGS_NoMipmaps;
		Tex->NeverStream = true;
		Tex->AddressX = Tex->AddressY = TA_Clamp;
		Tex->PostEditChange();
		Save(Tex);
		return { Tex, Size, Spacing };
	}

	/**
	 * Move every vertex by the ground height under it less the ground height under
	 * its instance's origin, as the game does for forests and the like.
	 */
	void FollowTerrain(UMaterial* M, const FHeights& Heights)
	{
		auto* Vertex = Expr<UMaterialExpressionWorldPosition>(M, -900, 600);
		Vertex->WorldPositionShaderOffset = WPT_ExcludeAllShaderOffsets;
		auto* Zero = Expr<UMaterialExpressionConstant3Vector>(M, -1200, 750);
		Zero->Constant = FLinearColor(0.f, 0.f, 0.f);
		auto* Origin = Expr<UMaterialExpressionTransformPosition>(M, -900, 750);
		Origin->TransformSourceType = TRANSFORMPOSSOURCE_Instance;
		Origin->TransformType = TRANSFORMPOSSOURCE_World;
		Origin->Input.Connect(0, Zero);
		auto* Map = Expr<UMaterialExpressionTextureObjectParameter>(M, -900, 900);
		Map->ParameterName = TEXT("Heights");
		Map->Texture = Heights.Texture;
		Map->SamplerType = SAMPLERTYPE_LinearGrayscale;
		auto* Offset = Custom(M, -500, 700,
			FString::Printf(
				TEXT("float2 a = (Vertex.xy / %f + 0.5) / %d.0;\n")
				TEXT("float2 b = (Origin.xy / %f + 0.5) / %d.0;\n")
				TEXT("float up = Texture2DSampleLevel(Map, MapSampler, a, 0).r - Texture2DSampleLevel(Map, MapSampler, b, 0).r;\n")
				TEXT("return float3(0, 0, up);"),
				Heights.Spacing, Heights.Size, Heights.Spacing, Heights.Size),
			CMOT_Float3, { TEXT("Vertex"), TEXT("Origin"), TEXT("Map") });
		Offset->Inputs[0].Input.Connect(0, Vertex);
		Offset->Inputs[1].Input.Connect(0, Origin);
		Offset->Inputs[2].Input.Connect(0, Map);
		UMaterialEditingLibrary::ConnectMaterialProperty(Offset, TEXT(""), MP_WorldPositionOffset);
		M->MaxWorldPositionOffsetDisplacement = 15000.f;
	}

	/** Master material for game meshes: BaseTexture × Tint. */
	UMaterial* MakeObjectMaterial(const FString& Name, EObjectBlend Blend, const FHeights* Follow = nullptr)
	{
		UMaterial* M = NewAsset<UMaterial>(FString(Root) / TEXT("Materials"), Name);
		M->BlendMode = Blend == EObjectBlend::Opaque ? BLEND_Opaque
			: Blend == EObjectBlend::Masked ? BLEND_Masked
			: Blend == EObjectBlend::Translucent ? BLEND_Translucent : BLEND_Additive;
		M->TwoSided = Blend != EObjectBlend::Opaque;
		M->bUsedWithInstancedStaticMeshes = true;
		M->bUsedWithNanite = Blend == EObjectBlend::Opaque || Blend == EObjectBlend::Masked;
		M->OpacityMaskClipValue = 0.4f;

		auto* Tex = Expr<UMaterialExpressionTextureSampleParameter2D>(M, -700, 0);
		Tex->ParameterName = TEXT("BaseTexture");
		Tex->Texture = LoadObject<UTexture2D>(nullptr, TEXT("/Engine/EngineResources/WhiteSquareTexture.WhiteSquareTexture"));
		auto* Tint = Expr<UMaterialExpressionVectorParameter>(M, -700, 300);
		Tint->ParameterName = TEXT("Tint");
		Tint->DefaultValue = FLinearColor::White;
		auto* Mul = Expr<UMaterialExpressionMultiply>(M, -350, 100);
		Mul->A.Connect(0, Tex);
		Mul->B.Connect(0, Tint);

		if (Blend == EObjectBlend::Additive)
		{
			M->SetShadingModel(MSM_Unlit);
			UMaterialEditingLibrary::ConnectMaterialProperty(Mul, TEXT(""), MP_EmissiveColor);
		}
		else
		{
			UMaterialEditingLibrary::ConnectMaterialProperty(Mul, TEXT(""), MP_BaseColor);
			auto* Rough = Expr<UMaterialExpressionConstant>(M, -350, 300);
			Rough->R = 0.85f;
			UMaterialEditingLibrary::ConnectMaterialProperty(Rough, TEXT(""), MP_Roughness);
		}
		if (Blend == EObjectBlend::Masked)
		{
			UMaterialEditingLibrary::ConnectMaterialProperty(Tex, TEXT("A"), MP_OpacityMask);
			// Mostly leaves: let light through, or the side away from the sun is black.
			M->SetShadingModel(MSM_TwoSidedFoliage);
			UMaterialEditingLibrary::ConnectMaterialProperty(Mul, TEXT(""), MP_SubsurfaceColor);
		}
		else if (Blend == EObjectBlend::Translucent)
		{
			UMaterialEditingLibrary::ConnectMaterialProperty(Tex, TEXT("A"), MP_Opacity);
		}
		if (Follow)
		{
			FollowTerrain(M, *Follow);
		}
		UMaterialEditingLibrary::RecompileMaterial(M);
		Save(M);
		return M;
	}

	/**
	 * Landscape material: the game's own painted island as a macro colour map, with
	 * each layer's game texture tiled as close-up detail and faded out with distance.
	 */
	UMaterial* MakeTerrainMaterial(const FString& PackagePath, UTexture2D* Albedo, const TArray<TPair<FName, UTexture2D*>>& Layers, float LandscapeQuads)
	{
		UMaterial* M = NewAsset<UMaterial>(PackagePath, TEXT("M_Terrain"));
		M->bUsedWithNanite = true;

		auto* MacroUV = Expr<UMaterialExpressionLandscapeLayerCoords>(M, -1400, -400);
		MacroUV->MappingScale = LandscapeQuads;
		auto* Macro = Expr<UMaterialExpressionTextureSampleParameter2D>(M, -1100, -400);
		Macro->ParameterName = TEXT("MacroAlbedo");
		Macro->Texture = Albedo;
		Macro->Coordinates.Connect(0, MacroUV);

		auto* DetailUV = Expr<UMaterialExpressionLandscapeLayerCoords>(M, -1400, 200);
		DetailUV->MappingScale = 3.0f;
		auto* Blend = Expr<UMaterialExpressionLandscapeLayerBlend>(M, -700, 200);
		int32 Y = 0;
		for (const TPair<FName, UTexture2D*>& L : Layers)
		{
			auto* T = Expr<UMaterialExpressionTextureSampleParameter2D>(M, -1100, 200 + Y);
			T->ParameterName = *FString::Printf(TEXT("Detail_%s"), *L.Key.ToString());
			T->Texture = L.Value;
			T->Coordinates.Connect(0, DetailUV);
			FLayerBlendInput& In = Blend->Layers.AddDefaulted_GetRef();
			In.LayerName = L.Key;
			In.BlendType = LB_WeightBlend;
			In.PreviewWeight = Y == 0 ? 1.f : 0.f;
			In.LayerInput.Connect(0, T);
			Y += 250;
		}

		auto* Strength = Expr<UMaterialExpressionScalarParameter>(M, -700, -150);
		Strength->ParameterName = TEXT("DetailStrength");
		Strength->DefaultValue = 1.0f;
		auto* Depth = Expr<UMaterialExpressionPixelDepth>(M, -700, -50);
		// Detail is relative: divide by its own luminance average so the macro map
		// keeps the island's colours, and fade it out with distance to avoid tiling.
		auto* Combine = Custom(M, -350, -200,
			TEXT("float l = max(dot(Detail, float3(0.3, 0.59, 0.11)), 1e-3);\n")
			TEXT("float3 d = Detail / (0.6 * l + 0.4 * 0.18);\n")
			TEXT("float fade = saturate(1 - Depth / 8000.0);\n")
			TEXT("return Macro * lerp(1.0, d, Strength * fade);"),
			CMOT_Float3, { TEXT("Macro"), TEXT("Detail"), TEXT("Strength"), TEXT("Depth") });
		Combine->Inputs[0].Input.Connect(0, Macro);
		Combine->Inputs[1].Input.Connect(0, Blend);
		Combine->Inputs[2].Input.Connect(0, Strength);
		Combine->Inputs[3].Input.Connect(0, Depth);
		UMaterialEditingLibrary::ConnectMaterialProperty(Combine, TEXT(""), MP_BaseColor);
		auto* Rough = Expr<UMaterialExpressionConstant>(M, -350, 100);
		Rough->R = 0.9f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Rough, TEXT(""), MP_Roughness);
		UMaterialEditingLibrary::RecompileMaterial(M);
		Save(M);
		return M;
	}

	/** Single-layer water with procedural swell. */
	UMaterial* MakeWaterMaterial()
	{
		UMaterial* M = NewAsset<UMaterial>(FString(Root) / TEXT("Materials"), TEXT("M_Water"));
		M->SetShadingModel(MSM_SingleLayerWater);
		M->BlendMode = BLEND_Opaque;

		auto* Color = Expr<UMaterialExpressionConstant3Vector>(M, -400, -200);
		Color->Constant = FLinearColor(0.02f, 0.08f, 0.1f);
		UMaterialEditingLibrary::ConnectMaterialProperty(Color, TEXT(""), MP_BaseColor);
		auto* Rough = Expr<UMaterialExpressionConstant>(M, -400, -50);
		Rough->R = 0.04f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Rough, TEXT(""), MP_Roughness);

		auto* WP = Expr<UMaterialExpressionWorldPosition>(M, -800, 100);
		auto* Time = Expr<UMaterialExpressionTime>(M, -800, 250);
		auto* Waves = Custom(M, -400, 100,
			TEXT("float2 p = WorldPos.xy * 0.001;\n")
			TEXT("float2 g = 0;\n")
			TEXT("float2 dirs[4] = { float2(1, 0.3), float2(-0.4, 1), float2(0.7, -0.8), float2(-1, -0.2) };\n")
			TEXT("float freqs[4] = { 1.3, 2.1, 3.7, 6.3 };\n")
			TEXT("for (int i = 0; i < 4; i++) {\n")
			TEXT("  float2 d = normalize(dirs[i]);\n")
			TEXT("  float ph = dot(p, d) * freqs[i] * 6.2831 + T * (0.6 + 0.3 * i);\n")
			TEXT("  g += d * cos(ph) * (0.12 / (1 + i));\n")
			TEXT("}\n")
			TEXT("return normalize(float3(-g, 1));"),
			CMOT_Float3, { TEXT("WorldPos"), TEXT("T") });
		Waves->Inputs[0].Input.Connect(0, WP);
		Waves->Inputs[1].Input.Connect(0, Time);
		UMaterialEditingLibrary::ConnectMaterialProperty(Waves, TEXT(""), MP_Normal);

		// Opacity is how much of the surface covers the water itself; at the default of
		// one nothing under the sea shows, however shallow.
		auto* Cover = Expr<UMaterialExpressionConstant>(M, -400, 50);
		Cover->R = 0.f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Cover, TEXT(""), MP_Opacity);

		auto* Out = Expr<UMaterialExpressionSingleLayerWaterMaterialOutput>(M, 0, 300);
		auto* Scatter = Expr<UMaterialExpressionConstant3Vector>(M, -400, 400);
		// Per centimetre: clear enough in the shallows for the beach to fade into the
		// sea, as the game's coast does, and opaque a few metres down.
		Scatter->Constant = FLinearColor(0.0008f, 0.0025f, 0.002f);
		auto* Absorb = Expr<UMaterialExpressionConstant3Vector>(M, -400, 550);
		Absorb->Constant = FLinearColor(0.012f, 0.0035f, 0.0022f);
		Out->ScatteringCoefficients.Connect(0, Scatter);
		Out->AbsorptionCoefficients.Connect(0, Absorb);
		UMaterialEditingLibrary::RecompileMaterial(M);
		Save(M);
		return M;
	}

	/** An additive, unlit material for glows. */
	UMaterial* NewGlowMaterial(const FString& Name)
	{
		UMaterial* M = NewAsset<UMaterial>(FString(Root) / TEXT("Materials"), Name);
		M->SetShadingModel(MSM_Unlit);
		M->BlendMode = BLEND_Additive;
		return M;
	}

	/**
	 * One mote of a sparkle, drawn as a small glowing ball. The material alone moves
	 * it: each instance rises in a slow spiral, grows, fades and starts over. Its
	 * custom data says when it starts, where around the column and how far out.
	 */
	void MakeMoteMaterial()
	{
		UMaterial* M = NewGlowMaterial(TEXT("M_FxMote"));
		M->bUsedWithInstancedStaticMeshes = true;

		auto* Data = Expr<UMaterialExpressionPerInstanceCustomData3Vector>(M, -1400, 0);
		Data->DataIndex = 0;
		auto* Time = Expr<UMaterialExpressionTime>(M, -1400, 150);
		auto Scalar = [M](const TCHAR* Name, float Default, int32 Y)
		{
			auto* P = Expr<UMaterialExpressionScalarParameter>(M, -1400, Y);
			P->ParameterName = Name;
			P->DefaultValue = Default;
			return P;
		};
		auto* Radius = Scalar(TEXT("Radius"), 90.f, 250);
		auto* Height = Scalar(TEXT("Height"), 500.f, 330);
		auto* Period = Scalar(TEXT("Period"), 3.f, 410);

		auto* WorldPos = Expr<UMaterialExpressionWorldPosition>(M, -1400, 500);
		auto* Zero = Expr<UMaterialExpressionConstant3Vector>(M, -1400, 600);
		Zero->Constant = FLinearColor(0.f, 0.f, 0.f);
		auto* Centre = Expr<UMaterialExpressionTransformPosition>(M, -1150, 600);
		Centre->TransformSourceType = TRANSFORMPOSSOURCE_Instance;
		Centre->TransformType = TRANSFORMPOSSOURCE_World;
		Centre->Input.Connect(0, Zero);

		auto* Eye = Expr<UMaterialExpressionCameraPositionWS>(M, -1150, 700);

		auto* Move = Custom(M, -700, 200,
			TEXT("float age = frac(T / Period + Data.x);\n")
			TEXT("float angle = Data.y * 6.2831853 + age * 3.5;\n")
			TEXT("float r = Radius * Data.z * (1.0 - 0.5 * age);\n")
			// Far away a mote would be smaller than a pixel and vanish.
			TEXT("float grow = sin(age * 3.1415927) * max(1.0, distance(Eye, Centre) / 3500.0);\n")
			TEXT("return float3(cos(angle) * r, sin(angle) * r, age * Height) + (Centre - WorldPos) * (1.0 - grow);"),
			CMOT_Float3, { TEXT("Data"), TEXT("T"), TEXT("Radius"), TEXT("Height"), TEXT("Period"), TEXT("WorldPos"), TEXT("Centre"), TEXT("Eye") });
		UMaterialExpression* const MoveInputs[] = { Data, Time, Radius, Height, Period, WorldPos, Centre, Eye };
		for (int32 i = 0; i < UE_ARRAY_COUNT(MoveInputs); ++i)
		{
			Move->Inputs[i].Input.Connect(0, MoveInputs[i]);
		}
		UMaterialEditingLibrary::ConnectMaterialProperty(Move, TEXT(""), MP_WorldPositionOffset);

		// Custom data only exists per vertex, so work the life cycle out there.
		auto* Life = Custom(M, -900, -150,
			TEXT("float age = frac(T / Period + Data.x);\n")
			TEXT("return sin(age * 3.1415927) * (0.65 + 0.35 * sin(T * 8.0 + Data.y * 40.0));"),
			CMOT_Float1, { TEXT("Data"), TEXT("T"), TEXT("Period") });
		Life->Inputs[0].Input.Connect(0, Data);
		Life->Inputs[1].Input.Connect(0, Time);
		Life->Inputs[2].Input.Connect(0, Period);
		auto* Passed = Expr<UMaterialExpressionVertexInterpolator>(M, -650, -150);
		Passed->Input.Connect(0, Life);

		auto* Color = Expr<UMaterialExpressionVectorParameter>(M, -700, -400);
		Color->ParameterName = TEXT("Color");
		Color->DefaultValue = FLinearColor(1.f, 0.7f, 0.25f);
		auto* Normal = Expr<UMaterialExpressionPixelNormalWS>(M, -700, -300);
		auto* View = Expr<UMaterialExpressionCameraVectorWS>(M, -700, -230);
		auto* Glow = Custom(M, -350, -300,
			TEXT("float core = pow(saturate(dot(Normal, View)), 4.0);\n")
			TEXT("return Color * core * Life * 14.0;"),
			CMOT_Float3, { TEXT("Color"), TEXT("Normal"), TEXT("View"), TEXT("Life") });
		UMaterialExpression* const GlowInputs[] = { Color, Normal, View, Passed };
		for (int32 i = 0; i < UE_ARRAY_COUNT(GlowInputs); ++i)
		{
			Glow->Inputs[i].Input.Connect(0, GlowInputs[i]);
		}
		UMaterialEditingLibrary::ConnectMaterialProperty(Glow, TEXT(""), MP_EmissiveColor);
		UMaterialEditingLibrary::RecompileMaterial(M);
		Save(M);
	}

	/**
	 * A shaft of light on a cylinder: bright down the middle and fading to its edges,
	 * with streaks and pulses of energy travelling up it.
	 */
	void MakeBeamMaterial()
	{
		UMaterial* M = NewGlowMaterial(TEXT("M_FxBeam"));
		M->TwoSided = false;

		auto Scalar = [M](const TCHAR* Name, float Default, int32 Y)
		{
			auto* P = Expr<UMaterialExpressionScalarParameter>(M, -900, Y);
			P->ParameterName = Name;
			P->DefaultValue = Default;
			return P;
		};
		auto* Color = Expr<UMaterialExpressionVectorParameter>(M, -900, -300);
		Color->ParameterName = TEXT("Color");
		Color->DefaultValue = FLinearColor(1.f, 0.07f, 0.05f);
		auto* Intensity = Scalar(TEXT("Intensity"), 4.f, -150);
		auto* Sharpness = Scalar(TEXT("Sharpness"), 3.f, -80);
		auto* Length = Scalar(TEXT("Length"), 100000.f, -10);
		auto* Base = Scalar(TEXT("Base"), 0.f, 60);
		auto* WorldPos = Expr<UMaterialExpressionWorldPosition>(M, -900, 150);
		auto* Normal = Expr<UMaterialExpressionPixelNormalWS>(M, -900, 250);
		auto* View = Expr<UMaterialExpressionCameraVectorWS>(M, -900, 320);
		auto* Time = Expr<UMaterialExpressionTime>(M, -900, 390);

		auto* Glow = Custom(M, -400, 0,
			TEXT("float h = WorldPos.z - Base;\n")
			TEXT("float2 n = normalize(Normal.xy + 1e-5);\n")
			// Measured in the ground plane, so the profile holds from above too.
			TEXT("float facing = abs(dot(n, normalize(View.xy + 1e-5))) * step(abs(Normal.z), 0.5);\n")
			TEXT("float soft = pow(saturate(facing), Sharpness);\n")
			TEXT("float a = atan2(n.y, n.x);\n")
			TEXT("float streak = 0.7 + 0.3 * sin(a * 3.0 + h * 0.0016 - T * 2.4) * sin(a * 5.0 - h * 0.0007 - T * 1.1);\n")
			TEXT("float pulse = pow(0.5 + 0.5 * sin(h * 0.0011 - T * 2.6), 14.0);\n")
			TEXT("float fade = smoothstep(0.0, 600.0, h) * (1.0 - smoothstep(Length * 0.25, Length, h));\n")
			TEXT("float3 hot = lerp(Color, float3(1, 1, 1), 0.35 * pow(saturate(facing), 12.0));\n")
			TEXT("return hot * Intensity * soft * (streak + 0.8 * pulse) * fade;"),
			CMOT_Float3, { TEXT("Color"), TEXT("Intensity"), TEXT("Sharpness"), TEXT("Length"), TEXT("Base"), TEXT("WorldPos"),
				TEXT("Normal"), TEXT("View"), TEXT("T") });
		UMaterialExpression* const Inputs[] = { Color, Intensity, Sharpness, Length, Base, WorldPos, Normal, View, Time };
		for (int32 i = 0; i < UE_ARRAY_COUNT(Inputs); ++i)
		{
			Glow->Inputs[i].Input.Connect(0, Inputs[i]);
		}
		UMaterialEditingLibrary::ConnectMaterialProperty(Glow, TEXT(""), MP_EmissiveColor);
		UMaterialEditingLibrary::RecompileMaterial(M);
		Save(M);
	}

	struct FMaterialKey
	{
		FString Texture;
		FLinearColor Color;
		EObjectBlend Blend;
	};

	struct FImporter
	{
		FString ExportDir;
		TMap<FString, UTexture2D*> Textures;
		TMap<FString, UMaterialInstanceConstant*> Instances;
		UMaterial* Masters[4] = {};

		UTexture2D* MeshTexture(const FString& File)
		{
			if (UTexture2D** Found = Textures.Find(File))
			{
				return *Found;
			}
			UTexture2D* T = ImportTexture(ExportDir / TEXT("meshes") / File, FString(Root) / TEXT("Textures"), TEXT("T_") + FPaths::GetBaseFilename(File), true);
			Textures.Add(File, T);
			return T;
		}

		UMaterialInterface* Material(const TSharedPtr<FJsonObject>& J)
		{
			FString Texture;
			J->TryGetStringField(TEXT("texture"), Texture);
			const TArray<TSharedPtr<FJsonValue>>& C = J->GetArrayField(TEXT("color"));
			const FColor Srgb(uint8(C[0]->AsNumber()), uint8(C[1]->AsNumber()), uint8(C[2]->AsNumber()), uint8(C[3]->AsNumber()));
			const FString BlendName = J->GetStringField(TEXT("blend"));
			const EObjectBlend Blend = BlendName == TEXT("masked") ? EObjectBlend::Masked
				: BlendName == TEXT("translucent") ? EObjectBlend::Translucent
				: BlendName == TEXT("additive") ? EObjectBlend::Additive : EObjectBlend::Opaque;
			// Textured materials ignore the colour (it is usually unset).
			const FLinearColor Tint = Texture.IsEmpty() ? FLinearColor::FromSRGBColor(Srgb) : FLinearColor::White;
			const FString Key = FString::Printf(TEXT("%s_%s_%d"), Texture.IsEmpty() ? TEXT("Solid") : *FPaths::GetBaseFilename(Texture),
				*Srgb.ToHex(), int32(Blend));
			if (UMaterialInstanceConstant** Found = Instances.Find(Key))
			{
				return *Found;
			}
			UMaterialInstanceConstant* MI = NewAsset<UMaterialInstanceConstant>(FString(Root) / TEXT("Materials/Instances"), TEXT("MI_") + Key);
			MI->SetParentEditorOnly(Masters[int32(Blend)]);
			if (!Texture.IsEmpty())
			{
				if (UTexture2D* T = MeshTexture(Texture))
				{
					MI->SetTextureParameterValueEditorOnly(FMaterialParameterInfo(TEXT("BaseTexture")), T);
				}
			}
			MI->SetVectorParameterValueEditorOnly(FMaterialParameterInfo(TEXT("Tint")), Tint);
			MI->PostEditChange();
			Save(MI);
			Instances.Add(Key, MI);
			return MI;
		}

		UStaticMesh* Mesh(const TSharedPtr<FJsonObject>& Entry)
		{
			const FString File = ExportDir / TEXT("meshes") / Entry->GetStringField(TEXT("file"));
			TArray<uint8> Data;
			if (!FFileHelper::LoadFileToArray(Data, *File) || Data.Num() < 8 || FMemory::Memcmp(Data.GetData(), "BWM1", 4) != 0)
			{
				UE_LOG(LogBW1Import, Error, TEXT("Bad mesh file %s"), *File);
				return nullptr;
			}
			int64 Off = 4;
			auto ReadU32 = [&](uint32& V) { if (Off + 4 > Data.Num()) return false; FMemory::Memcpy(&V, Data.GetData() + Off, 4); Off += 4; return true; };
			auto ReadFloats = [&](float* Out, int64 N) { if (Off + 4 * N > Data.Num()) return false; FMemory::Memcpy(Out, Data.GetData() + Off, 4 * N); Off += 4 * N; return true; };

			const TArray<TSharedPtr<FJsonValue>>& Mats = Entry->GetArrayField(TEXT("materials"));
			TArray<UMaterialInterface*> SlotMaterials;
			bool bNaniteOk = true;
			for (const TSharedPtr<FJsonValue>& V : Mats)
			{
				const FString B = V->AsObject()->GetStringField(TEXT("blend"));
				bNaniteOk &= B == TEXT("opaque") || B == TEXT("masked");
				SlotMaterials.Add(Material(V->AsObject()));
			}

			FMeshDescription MD;
			FStaticMeshAttributes Attrs(MD);
			Attrs.Register();
			TVertexAttributesRef<FVector3f> Positions = Attrs.GetVertexPositions();
			TVertexInstanceAttributesRef<FVector3f> Normals = Attrs.GetVertexInstanceNormals();
			TVertexInstanceAttributesRef<FVector2f> UVs = Attrs.GetVertexInstanceUVs();
			UVs.SetNumChannels(1);
			TPolygonGroupAttributesRef<FName> SlotNames = Attrs.GetPolygonGroupMaterialSlotNames();

			uint32 SectionCount = 0;
			ReadU32(SectionCount);
			// One polygon group per material: the build gives the n-th group the n-th
			// material, so several sharing one would leave the rest without.
			TMap<uint32, FPolygonGroupID> Groups;
			TArray<uint32> GroupMaterials;
			int32 Triangles = 0;
			for (uint32 S = 0; S < SectionCount; ++S)
			{
				uint32 MatIndex, NumV, NumI;
				if (!ReadU32(MatIndex) || !ReadU32(NumV) || !ReadU32(NumI))
				{
					return nullptr;
				}
				TArray<float> P, N, T;
				P.SetNumUninitialized(NumV * 3);
				N.SetNumUninitialized(NumV * 3);
				T.SetNumUninitialized(NumV * 2);
				TArray<uint32> I;
				I.SetNumUninitialized(NumI);
				if (!ReadFloats(P.GetData(), NumV * 3) || !ReadFloats(N.GetData(), NumV * 3) || !ReadFloats(T.GetData(), NumV * 2)
					|| Off + 4 * int64(NumI) > Data.Num())
				{
					return nullptr;
				}
				FMemory::Memcpy(I.GetData(), Data.GetData() + Off, 4 * NumI);
				Off += 4 * NumI;

				TArray<FVertexInstanceID> Inst;
				Inst.Reserve(NumV);
				for (uint32 V = 0; V < NumV; ++V)
				{
					const FVertexID Vid = MD.CreateVertex();
					Positions[Vid] = FVector3f(P[V * 3], P[V * 3 + 1], P[V * 3 + 2]);
					const FVertexInstanceID Iid = MD.CreateVertexInstance(Vid);
					FVector3f Nrm(N[V * 3], N[V * 3 + 1], N[V * 3 + 2]);
					Normals[Iid] = Nrm.GetSafeNormal(UE_SMALL_NUMBER, FVector3f::ZAxisVector);
					UVs.Set(Iid, 0, FVector2f(T[V * 2], T[V * 2 + 1]));
					Inst.Add(Iid);
				}
				for (uint32 K = 0; K + 2 < NumI; K += 3)
				{
					const uint32 A = I[K], B = I[K + 1], C = I[K + 2];
					if (A >= NumV || B >= NumV || C >= NumV || A == B || B == C || A == C)
					{
						continue;
					}
					if (!Groups.Contains(MatIndex))
					{
						const FPolygonGroupID Group = MD.CreatePolygonGroup();
						SlotNames[Group] = *FString::Printf(TEXT("Slot%u"), MatIndex);
						Groups.Add(MatIndex, Group);
						GroupMaterials.Add(MatIndex);
					}
					MD.CreateTriangle(Groups[MatIndex], { Inst[A], Inst[B], Inst[C] });
					++Triangles;
				}
			}
			if (Triangles == 0)
			{
				return nullptr;
			}

			const int32 Index = int32(Entry->GetNumberField(TEXT("index")));
			const FString Name = FString::Printf(TEXT("SM_%03d_%s"), Index, *Entry->GetStringField(TEXT("name")));
			UStaticMesh* SM = NewAsset<UStaticMesh>(FString(Root) / TEXT("Meshes"), Name);
			for (int32 S = 0; S < SlotMaterials.Num(); ++S)
			{
				const FName Slot = *FString::Printf(TEXT("Slot%d"), S);
				SM->GetStaticMaterials().Add(FStaticMaterial(SlotMaterials[S], Slot, Slot));
			}
			FStaticMeshSourceModel& Src = SM->AddSourceModel();
			Src.BuildSettings.bRecomputeNormals = false;
			Src.BuildSettings.bRecomputeTangents = true;
			Src.BuildSettings.bGenerateLightmapUVs = false;
			Src.BuildSettings.bBuildReversedIndexBuffer = false;
			SM->CreateMeshDescription(0, MoveTemp(MD));
			SM->CommitMeshDescription(0);
			FMeshNaniteSettings Nanite = SM->GetNaniteSettings();
			Nanite.bEnabled = bNaniteOk;
			SM->SetNaniteSettings(Nanite);
			// A material without triangles has no group, which shifts those after it.
			for (int32 S = 0; S < GroupMaterials.Num(); ++S)
			{
				SM->GetSectionInfoMap().Set(0, S, FMeshSectionInfo(int32(GroupMaterials[S])));
			}
			SM->GetOriginalSectionInfoMap().CopyFrom(SM->GetSectionInfoMap());
			SM->Build(/*bInSilent=*/true);
			SM->PostEditChange();
			Save(SM);
			return SM;
		}
	};
}

UBW1ImportCommandlet::UBW1ImportCommandlet()
{
	IsClient = false;
	IsEditor = true;
	IsServer = false;
	LogToConsole = true;
}

int32 UBW1ImportCommandlet::Main(const FString& Params)
{
	using namespace BW1Import;

	FString ExportDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir(), TEXT("../../local/export"));
	FParse::Value(*Params, TEXT("Export="), ExportDir);
	FString LandName = TEXT("land1");
	FParse::Value(*Params, TEXT("Land="), LandName);
	const bool bSkipMeshes = FParse::Param(*Params, TEXT("SkipMeshes"));

	FImporter Imp;
	Imp.ExportDir = ExportDir;
	Imp.Masters[int32(EObjectBlend::Opaque)] = MakeObjectMaterial(TEXT("M_Object"), EObjectBlend::Opaque);
	Imp.Masters[int32(EObjectBlend::Masked)] = MakeObjectMaterial(TEXT("M_ObjectMasked"), EObjectBlend::Masked);
	Imp.Masters[int32(EObjectBlend::Translucent)] = MakeObjectMaterial(TEXT("M_ObjectTranslucent"), EObjectBlend::Translucent);
	Imp.Masters[int32(EObjectBlend::Additive)] = MakeObjectMaterial(TEXT("M_ObjectAdditive"), EObjectBlend::Additive);
	UMaterial* Water = MakeWaterMaterial();
	MakeMoteMaterial();
	MakeBeamMaterial();

	// Meshes.
	TArray<UStaticMesh*> Meshes;
	if (!bSkipMeshes)
	{
		const TSharedPtr<FJsonValue> MeshIndex = LoadJson(ExportDir / TEXT("meshes/meshes.json"));
		if (!MeshIndex)
		{
			return 1;
		}
		for (const TSharedPtr<FJsonValue>& V : MeshIndex->AsArray())
		{
			const TSharedPtr<FJsonObject> Entry = V->AsObject();
			const int32 Index = int32(Entry->GetNumberField(TEXT("index")));
			if (Meshes.Num() <= Index)
			{
				Meshes.SetNum(Index + 1);
			}
			Meshes[Index] = Imp.Mesh(Entry);
			if (Index % 50 == 0)
			{
				UE_LOG(LogBW1Import, Display, TEXT("Meshes: %d"), Index);
			}
		}
	}

	// Landscape inputs.
	const FString LandDir = ExportDir / LandName;
	const TSharedPtr<FJsonValue> LandJson = LoadJson(LandDir / TEXT("land.json"));
	if (!LandJson)
	{
		return 1;
	}
	const TSharedPtr<FJsonObject> Land = LandJson->AsObject();
	const int32 Size = int32(Land->GetNumberField(TEXT("size")));
	const double ScaleXY = Land->GetNumberField(TEXT("scale_xy"));
	const double ScaleZ = Land->GetNumberField(TEXT("scale_z"));
	const double SeaLevel = Land->GetNumberField(TEXT("sea_level_cm"));
	const double MapSize = Land->GetNumberField(TEXT("map_size_cm"));
	const FString LandPath = FString(Root) / LandName;
	const FHeights Heights = ImportHeights(LandDir / Land->GetStringField(TEXT("heightmap")), LandPath, Size, ScaleXY, ScaleZ);
	if (!Heights.Texture)
	{
		return 1;
	}
	const TArray<UMaterial*> Draped = {
		MakeObjectMaterial(TEXT("M_ObjectDraped"), EObjectBlend::Opaque, &Heights),
		MakeObjectMaterial(TEXT("M_ObjectMaskedDraped"), EObjectBlend::Masked, &Heights),
		MakeObjectMaterial(TEXT("M_ObjectTranslucentDraped"), EObjectBlend::Translucent, &Heights),
		MakeObjectMaterial(TEXT("M_ObjectAdditiveDraped"), EObjectBlend::Additive, &Heights),
	};
	// Quick enough to iterate on materials: the meshes and the map keep theirs.
	if (FParse::Param(*Params, TEXT("MaterialsOnly")))
	{
		return 0;
	}
	UTexture2D* Albedo = ImportTexture(LandDir / Land->GetStringField(TEXT("albedo")), LandPath, TEXT("T_MacroAlbedo"), true);
	TArray<TPair<FName, UTexture2D*>> Layers;
	TArray<FString> WeightFiles;
	for (const TSharedPtr<FJsonValue>& V : Land->GetArrayField(TEXT("layers")))
	{
		const TSharedPtr<FJsonObject> L = V->AsObject();
		const FString Name = L->GetStringField(TEXT("name"));
		FString Detail;
		UTexture2D* DetailTex = L->TryGetStringField(TEXT("detail"), Detail)
			? ImportTexture(LandDir / Detail, LandPath, TEXT("T_Detail_") + Name, true) : nullptr;
		Layers.Emplace(*Name, DetailTex);
		WeightFiles.Add(LandDir / L->GetStringField(TEXT("weightmap")));
	}
	UMaterial* Terrain = MakeTerrainMaterial(LandPath, Albedo, Layers, float(Size - 1));

	// The map.
	UWorld* World = UEditorLoadingAndSavingUtils::NewBlankMap(false);
	if (!World)
	{
		UE_LOG(LogBW1Import, Error, TEXT("Could not create a map"));
		return 1;
	}
	ULandscapeEditorSubsystem* LandscapeEd = GEditor->GetEditorSubsystem<ULandscapeEditorSubsystem>();
	const int32 Quads = Size - 1;
	const int32 QuadsPerSection = 63, SectionsPerComponent = 2;
	const int32 Components = Quads / (QuadsPerSection * SectionsPerComponent);
	const FVector Centre(Quads * ScaleXY * 0.5, Quads * ScaleXY * 0.5, 0.0);
	ALandscape* Landscape = LandscapeEd->CreateLandscape(Centre, FRotator::ZeroRotator, FVector(ScaleXY, ScaleXY, ScaleZ),
		FIntPoint(Components, Components), SectionsPerComponent, QuadsPerSection, Terrain, 2);
	if (!Landscape)
	{
		UE_LOG(LogBW1Import, Error, TEXT("CreateLandscape failed"));
		return 1;
	}
	Landscape->SetActorLabel(TEXT("Island"));
	LandscapeEd->ImportHeightmapFromFile(Landscape, TEXT("Layer"), LandDir / Land->GetStringField(TEXT("heightmap")));
	for (int32 i = 0; i < Layers.Num(); ++i)
	{
		const FString InfoPath = LandPath / TEXT("Layers") / (Layers[i].Key.ToString() + TEXT("_LayerInfo"));
		ULandscapeLayerInfoObject* Info = FPackageName::DoesPackageExist(InfoPath)
			? LoadObject<ULandscapeLayerInfoObject>(nullptr, *(InfoPath + TEXT(".") + FPaths::GetBaseFilename(InfoPath)))
			: LandscapeEd->CreateTargetLayerInfo(Layers[i].Key, LandPath / TEXT("Layers"));
		if (!Info)
		{
			UE_LOG(LogBW1Import, Error, TEXT("No layer info for %s"), *Layers[i].Key.ToString());
			continue;
		}
		if (!Landscape->UpdateTargetLayer(Layers[i].Key, FLandscapeTargetLayerSettings(Info)))
		{
			Landscape->AddTargetLayer(Layers[i].Key, FLandscapeTargetLayerSettings(Info));
		}
		LandscapeEd->ImportWeightmapFromFile(Landscape, TEXT("Layer"), Layers[i].Key, WeightFiles[i]);
	}

	// Edit layers merge on the GPU, normally on the editor's tick. Run that now
	// so the saved components hold the real heights (needs -AllowCommandletRendering).
	Landscape->ForceLayersFullUpdate();
	Landscape->ForceUpdateLayersContent();
	FlushRenderingCommands();
	{
		const FBox Bounds = Landscape->GetComponentsBoundingBox(true);
		UE_LOG(LogBW1Import, Display, TEXT("Landscape bounds Z %.0f..%.0f cm"), Bounds.Min.Z, Bounds.Max.Z);
	}

	// Sky, sun and atmosphere (all dynamic, for Lumen).
	ADirectionalLight* Sun = World->SpawnActor<ADirectionalLight>(FVector(0, 0, 100000), FRotator(-38.f, 35.f, 0.f));
	Sun->SetActorLabel(TEXT("Sun"));
	UDirectionalLightComponent* SunC = CastChecked<UDirectionalLightComponent>(Sun->GetLightComponent());
	SunC->SetMobility(EComponentMobility::Movable);
	SunC->SetIntensity(9.f);
	SunC->SetAtmosphereSunLight(true);
	SunC->SetDynamicShadowDistanceMovableLight(40000.f);
	World->SpawnActor<ASkyAtmosphere>()->SetActorLabel(TEXT("SkyAtmosphere"));
	ASkyLight* Sky = World->SpawnActor<ASkyLight>();
	Sky->SetActorLabel(TEXT("SkyLight"));
	Sky->GetLightComponent()->SetMobility(EComponentMobility::Movable);
	Sky->GetLightComponent()->bRealTimeCapture = true;
	AExponentialHeightFog* Fog = World->SpawnActor<AExponentialHeightFog>(FVector(0, 0, SeaLevel), FRotator::ZeroRotator);
	Fog->SetActorLabel(TEXT("HeightFog"));
	Fog->GetComponent()->SetFogDensity(0.004f);
	Fog->GetComponent()->SetVolumetricFog(true);
	World->SpawnActor<AVolumetricCloud>()->SetActorLabel(TEXT("Clouds"));
	APostProcessVolume* Post = World->SpawnActor<APostProcessVolume>();
	Post->SetActorLabel(TEXT("PostProcess"));
	Post->bUnbound = true;
	Post->Settings.bOverride_DynamicGlobalIlluminationMethod = true;
	Post->Settings.DynamicGlobalIlluminationMethod = EDynamicGlobalIlluminationMethod::Lumen;
	Post->Settings.bOverride_ReflectionMethod = true;
	Post->Settings.ReflectionMethod = EReflectionMethod::Lumen;

	// The sea: one big plane at the game's water level.
	UStaticMesh* Plane = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Plane.Plane"));
	AStaticMeshActor* Sea = World->SpawnActor<AStaticMeshActor>(FVector(MapSize * 0.5, MapSize * 0.5, SeaLevel), FRotator::ZeroRotator);
	Sea->SetActorLabel(TEXT("Sea"));
	Sea->GetStaticMeshComponent()->SetStaticMesh(Plane);
	Sea->GetStaticMeshComponent()->SetMaterial(0, Water);
	Sea->SetActorScale3D(FVector(MapSize * 6.0 / 100.0, MapSize * 6.0 / 100.0, 1.0));

	// The game mirror.
	ABW1World* Mirror = World->SpawnActor<ABW1World>();
	Mirror->SetActorLabel(TEXT("BlackAndWhite"));
	Mirror->MorphMaterials.Reset();
	for (UMaterial* M : Draped)
	{
		Mirror->MorphMaterials.Add(M);
	}
	Mirror->Meshes.Reset();
	for (UStaticMesh* M : Meshes)
	{
		Mirror->Meshes.Add(M);
	}
	Mirror->FallbackMesh = LoadObject<UStaticMesh>(nullptr, TEXT("/Engine/BasicShapes/Sphere.Sphere"));

	const FString MapPath = FString::Printf(TEXT("/Game/Maps/BW1_%s"), *LandName.Replace(TEXT("land"), TEXT("Land")));
	if (!UEditorLoadingAndSavingUtils::SaveMap(World, MapPath))
	{
		UE_LOG(LogBW1Import, Error, TEXT("Could not save %s"), *MapPath);
		return 1;
	}
	UEditorLoadingAndSavingUtils::SaveDirtyPackages(true, true);
	UE_LOG(LogBW1Import, Display, TEXT("Imported %d meshes and %s into %s"), Meshes.Num(), *LandName, *MapPath);
	return 0;
}
