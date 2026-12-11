#include "BW1ImportCommandlet.h"

#include "BW1Sky.h"
#include "BW1World.h"
#include "Components/StaticMeshComponent.h"
#include "Dom/JsonObject.h"
#include "Editor.h"
#include "Engine/PostProcessVolume.h"
#include "Engine/StaticMesh.h"
#include "Engine/StaticMeshActor.h"
#include "Engine/Texture2D.h"
#include "HAL/IConsoleManager.h"
#include "Engine/Texture2DArray.h"
#include "Engine/VolumeTexture.h"
#include "FileHelpers.h"
#include "IImageWrapper.h"
#include "IImageWrapperModule.h"
#include "Landscape.h"
#include "LandscapeEditorSubsystem.h"
#include "LandscapeGrassType.h"
#include "MaterialEditingLibrary.h"
#include "Materials/Material.h"
#include "Materials/MaterialExpressionComponentMask.h"
#include "Materials/MaterialExpressionConstant.h"
#include "Materials/MaterialExpressionConstant3Vector.h"
#include "Materials/MaterialExpressionCustom.h"
#include "Materials/MaterialExpressionLandscapeGrassOutput.h"
#include "Materials/MaterialExpressionLandscapeLayerCoords.h"
#include "Materials/MaterialExpressionMultiply.h"
#include "Materials/MaterialExpressionSaturate.h"
#include "Materials/MaterialExpressionLinearInterpolate.h"
#include "Materials/MaterialExpressionCameraPositionWS.h"
#include "Materials/MaterialExpressionCameraVectorWS.h"
#include "Materials/MaterialExpressionCollectionParameter.h"
#include "Materials/MaterialExpressionPerInstanceCustomData.h"
#include "Materials/MaterialExpressionPerInstanceRandom.h"
#include "Materials/MaterialExpressionPixelNormalWS.h"
#include "Materials/MaterialExpressionVertexInterpolator.h"
#include "Materials/MaterialExpressionVertexNormalWS.h"
#include "Materials/MaterialExpressionPixelDepth.h"
#include "Materials/MaterialExpressionSceneDepth.h"
#include "Materials/MaterialExpressionSceneDepthWithoutWater.h"
#include "Materials/MaterialExpressionShadowReplace.h"
#include "Materials/MaterialExpressionSkyAtmosphereLightDirection.h"
#include "Materials/MaterialExpressionTextureObject.h"
#include "Materials/MaterialExpressionAdd.h"
#include "Materials/MaterialExpressionScalarParameter.h"
#include "Materials/MaterialExpressionSubtract.h"
#include "Materials/MaterialExpressionSkyAtmosphereLightIlluminance.h"
#include "Materials/MaterialExpressionSkyAtmosphereViewLuminance.h"
#include "Materials/MaterialExpressionSingleLayerWaterMaterialOutput.h"
#include "Materials/MaterialExpressionTextureCoordinate.h"
#include "Materials/MaterialExpressionTextureSampleParameter2D.h"
#include "Materials/MaterialExpressionTextureObjectParameter.h"
#include "Materials/MaterialExpressionTime.h"
#include "Materials/MaterialExpressionTransform.h"
#include "Materials/MaterialExpressionTransformPosition.h"
#include "Materials/MaterialExpressionVectorParameter.h"
#include "Materials/MaterialExpressionVertexColor.h"
#include "Materials/MaterialExpressionWorldPosition.h"
#include "Materials/MaterialInstanceConstant.h"
#include "Materials/MaterialParameterCollection.h"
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

	/** Decode a PNG or JPEG to 8-bit BGRA. */
	bool LoadImage(const FString& File, TArray<uint8>& Bgra, int32& Width, int32& Height)
	{
		TArray<uint8> Compressed;
		if (!FFileHelper::LoadFileToArray(Compressed, *File))
		{
			UE_LOG(LogBW1Import, Error, TEXT("Cannot read %s"), *File);
			return false;
		}
		IImageWrapperModule& Images = FModuleManager::LoadModuleChecked<IImageWrapperModule>(TEXT("ImageWrapper"));
		const EImageFormat Format = Images.DetectImageFormat(Compressed.GetData(), Compressed.Num());
		TSharedPtr<IImageWrapper> Image = Format == EImageFormat::Invalid ? nullptr : Images.CreateImageWrapper(Format);
		if (!Image || !Image->SetCompressed(Compressed.GetData(), Compressed.Num()) || !Image->GetRaw(ERGBFormat::BGRA, 8, Bgra))
		{
			UE_LOG(LogBW1Import, Error, TEXT("Cannot decode %s"), *File);
			return false;
		}
		Width = Image->GetWidth();
		Height = Image->GetHeight();
		return true;
	}

	/**
	 * Import an image as a texture asset. One that things are cut out of by its
	 * alpha keeps as much of them in its smaller mips, or leaves thin out with distance.
	 */
	UTexture2D* ImportTexture(const FString& File, const FString& PackagePath, const FString& Name, bool bSRGB, float CutOutAt = 0.f)
	{
		TArray<uint8> Bgra;
		int32 Width = 0, Height = 0;
		if (!LoadImage(File, Bgra, Width, Height))
		{
			return nullptr;
		}
		UTexture2D* Tex = NewAsset<UTexture2D>(PackagePath, Name);
		Tex->Source.Init(Width, Height, 1, 1, TSF_BGRA8, Bgra.GetData());
		Tex->SRGB = bSRGB;
		Tex->CompressionSettings = TC_Default;
		Tex->LODGroup = TEXTUREGROUP_World;
		if (CutOutAt > 0.f)
		{
			Tex->bDoScaleMipsForAlphaCoverage = true;
			Tex->AlphaCoverageThresholds = FVector4(0.0, 0.0, 0.0, CutOutAt);
		}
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

	/** The alpha below which a masked material draws nothing. */
	const float CutOutAt = 0.4f;

	/** The island's heights in cm, for materials that follow the terrain. */
	struct FHeights
	{
		UTexture2D* Texture = nullptr;
		/** Vertices per side and the distance between them. */
		int32 Size = 0;
		float Spacing = 0.f;
		/** World position of the first vertex. */
		FVector2f Origin = FVector2f::ZeroVector;
	};

	FHeights ImportHeights(const FString& File, const FString& PackagePath, int32 Size, float Spacing, float ScaleZ, FVector2f Origin)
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
		return { Tex, Size, Spacing, Origin };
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
				TEXT("float2 a = ((Vertex.xy - float2(%f, %f)) / %f + 0.5) / %d.0;\n")
				TEXT("float2 b = ((Origin.xy - float2(%f, %f)) / %f + 0.5) / %d.0;\n")
				TEXT("float up = Texture2DSampleLevel(Map, MapSampler, a, 0).r - Texture2DSampleLevel(Map, MapSampler, b, 0).r;\n")
				TEXT("return float3(0, 0, up);"),
				Heights.Origin.X, Heights.Origin.Y, Heights.Spacing, Heights.Size,
				Heights.Origin.X, Heights.Origin.Y, Heights.Spacing, Heights.Size),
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
		M->OpacityMaskClipValue = CutOutAt;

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
	 * Master material for a building being built: the object material, cut off above
	 * the world height CutTop (set per building while the game runs).
	 */
	UMaterial* MakeCutMaterial()
	{
		UMaterial* M = NewAsset<UMaterial>(FString(Root) / TEXT("Materials"), TEXT("M_ObjectCut"));
		M->BlendMode = BLEND_Masked;
		// Open at the top: its inside shows.
		M->TwoSided = true;
		M->OpacityMaskClipValue = CutOutAt;
		auto* Tex = Expr<UMaterialExpressionTextureSampleParameter2D>(M, -700, 0);
		Tex->ParameterName = TEXT("BaseTexture");
		Tex->Texture = LoadObject<UTexture2D>(nullptr, TEXT("/Engine/EngineResources/WhiteSquareTexture.WhiteSquareTexture"));
		auto* Tint = Expr<UMaterialExpressionVectorParameter>(M, -700, 300);
		Tint->ParameterName = TEXT("Tint");
		Tint->DefaultValue = FLinearColor::White;
		auto* Mul = Expr<UMaterialExpressionMultiply>(M, -350, 100);
		Mul->A.Connect(0, Tex);
		Mul->B.Connect(0, Tint);
		UMaterialEditingLibrary::ConnectMaterialProperty(Mul, TEXT(""), MP_BaseColor);
		auto* Rough = Expr<UMaterialExpressionConstant>(M, -350, 300);
		Rough->R = 0.85f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Rough, TEXT(""), MP_Roughness);
		// A little light of its own, for what sits in a shadow it should not (an eyeball in a head).
		auto* Glow = Expr<UMaterialExpressionScalarParameter>(M, -700, 400);
		Glow->ParameterName = TEXT("Glow");
		Glow->DefaultValue = 0.f;
		auto* Shine = Expr<UMaterialExpressionMultiply>(M, -350, 400);
		Shine->A.Connect(0, Mul);
		Shine->B.Connect(0, Glow);
		UMaterialEditingLibrary::ConnectMaterialProperty(Shine, TEXT(""), MP_EmissiveColor);

		auto* Top = Expr<UMaterialExpressionScalarParameter>(M, -700, 500);
		Top->ParameterName = TEXT("CutTop");
		Top->DefaultValue = 1e7f;
		auto* World = Expr<UMaterialExpressionWorldPosition>(M, -700, 650);
		auto* Z = Expr<UMaterialExpressionComponentMask>(M, -500, 650);
		Z->R = false;
		Z->G = false;
		Z->B = true;
		Z->A = false;
		Z->Input.Connect(0, World);
		auto* Below = Expr<UMaterialExpressionSubtract>(M, -350, 550);
		Below->A.Connect(0, Top);
		Below->B.Connect(0, Z);
		// Within the height, what is not see-through in the texture: the bars of a fence
		// and the gaps of scaffolding, where the material's own is not opaque (UseAlpha).
		auto* Inside = Expr<UMaterialExpressionSaturate>(M, -200, 550);
		Inside->Input.Connect(0, Below);
		auto* UseAlpha = Expr<UMaterialExpressionScalarParameter>(M, -700, 150);
		UseAlpha->ParameterName = TEXT("UseAlpha");
		UseAlpha->DefaultValue = 0.f;
		auto* One = Expr<UMaterialExpressionConstant>(M, -700, 100);
		One->R = 1.f;
		auto* Seen = Expr<UMaterialExpressionLinearInterpolate>(M, -350, 450);
		Seen->A.Connect(0, One);
		Seen->B.Connect(4, Tex);
		Seen->Alpha.Connect(0, UseAlpha);
		auto* Mask = Expr<UMaterialExpressionMultiply>(M, -50, 500);
		Mask->A.Connect(0, Inside);
		Mask->B.Connect(0, Seen);
		UMaterialEditingLibrary::ConnectMaterialProperty(Mask, TEXT(""), MP_OpacityMask);
		UMaterialEditingLibrary::RecompileMaterial(M);
		Save(M);
		return M;
	}

	/** What the sky tells materials while the game runs: see ABW1Sky. */
	UMaterialParameterCollection* MakeSkyParameters()
	{
		const FString Path = ABW1Sky::ParametersPath;
		UMaterialParameterCollection* C = NewAsset<UMaterialParameterCollection>(FPaths::GetPath(Path), FPaths::GetBaseFilename(Path));
		FCollectionVectorParameter Light;
		Light.ParameterName = ABW1Sky::ShadowLightParameter;
		// The same from one import to the next, so that materials keep finding it.
		Light.Id = FGuid(0x42573153, 0x6B790000, 0, 1);
		// High in the south-east, for looking at a tree in the editor.
		Light.DefaultValue = FLinearColor(0.4f, 0.3f, 0.87f);
		C->VectorParameters.Add(Light);
		C->PostEditChange();
		Save(C);
		return C;
	}

	/**
	 * What a tree's material needs to know of its shape, in the mesh's own space.
	 * The crown is the ball of leaves that the cards stand for.
	 */
	struct FTreeShape
	{
		FVector3f Centre = FVector3f::ZeroVector;
		FVector3f Size = FVector3f::OneVector;
		/** The height its shadow is cast from: the underside of the crown. */
		float Skirt = 0.f;
		/** The crown in slices from its underside up: the middle of each, and in W how far its leaves reach from there. */
		TArray<FVector4f> Slices;
	};

	/** How far a tree's shadow may be moved from where its cards stand. */
	const float TreeShadowReach = 3000.f;
	/**
	 * How much of its height a crown keeps as it casts its shadow. Quite flat, its
	 * shadow on a rock face behind it has a ruler-straight top.
	 */
	const float TreeShadowDepth = 0.2f;

	/**
	 * Master material for trees. The game draws a tree as a few flat cards, and lit
	 * as what they are they look it: each has one brightness, and shades the others.
	 * So they are lit as the crown they stand for:
	 *
	 * - A point's normal is that of a ball around the crown, bulging towards whoever
	 *   looks at the card. The light then falls off across the tree as a whole.
	 * - The cards cast their shadow from under the crown, pressed all but flat there.
	 *   The ground and the trunk get it, the leaves do not get each other's.
	 * - A card seen edge-on is a line, so it thins out to nothing before that.
	 * - Leaves let light through, and each tree has its own shade of green.
	 */
	UMaterial* MakeTreeMaterial(UMaterialParameterCollection* SkyParameters)
	{
		UMaterial* M = NewAsset<UMaterial>(FString(Root) / TEXT("Materials"), TEXT("M_Tree"));
		M->BlendMode = BLEND_Masked;
		M->TwoSided = true;
		M->bUsedWithInstancedStaticMeshes = true;
		M->OpacityMaskClipValue = CutOutAt;
		M->SetShadingModel(MSM_TwoSidedFoliage);
		M->bTangentSpaceNormal = false;
		M->MaxWorldPositionOffsetDisplacement = TreeShadowReach;

		auto* Tex = Expr<UMaterialExpressionTextureSampleParameter2D>(M, -1300, -200);
		Tex->ParameterName = TEXT("BaseTexture");
		Tex->Texture = LoadObject<UTexture2D>(nullptr, TEXT("/Engine/EngineResources/WhiteSquareTexture.WhiteSquareTexture"));
		auto* Tint = Expr<UMaterialExpressionVectorParameter>(M, -1300, 50);
		Tint->ParameterName = TEXT("Tint");
		Tint->DefaultValue = FLinearColor::White;
		auto* Centre = Expr<UMaterialExpressionVectorParameter>(M, -1300, 250);
		Centre->ParameterName = TEXT("CrownCentre");
		Centre->DefaultValue = FLinearColor(0.f, 0.f, 800.f);
		auto* Size = Expr<UMaterialExpressionVectorParameter>(M, -1300, 450);
		Size->ParameterName = TEXT("CrownSize");
		Size->DefaultValue = FLinearColor(500.f, 500.f, 500.f);
		auto* Skirt = Expr<UMaterialExpressionScalarParameter>(M, -1300, 650);
		Skirt->ParameterName = TEXT("Skirt");
		Skirt->DefaultValue = 300.f;

		// Where the pixel is: in the world for its place in the crown, and from the
		// camera for the lie of its card, which wants the precision.
		auto* World = Expr<UMaterialExpressionWorldPosition>(M, -1300, 800);
		auto* Local = Expr<UMaterialExpressionTransformPosition>(M, -1000, 800);
		Local->TransformSourceType = TRANSFORMPOSSOURCE_World;
		Local->TransformType = TRANSFORMPOSSOURCE_Instance;
		Local->Input.Connect(0, World);
		auto* Near = Expr<UMaterialExpressionWorldPosition>(M, -1300, 950);
		Near->WorldPositionShaderOffset = WPT_CameraRelative;
		auto* ToCamera = Expr<UMaterialExpressionCameraVectorWS>(M, -1300, 1100);

		// The pixel's place in the crown: nothing at its centre, one at its surface.
		// Below the crown is the trunk, which is lit from its side and not from under.
		auto* Place = Custom(M, -700, 700,
			TEXT("float3 d = (Local - Centre.xyz) / Size.xyz;\n")
			TEXT("d.z = max(d.z, -0.3);\n")
			TEXT("return d;"),
			CMOT_Float3, { TEXT("Local"), TEXT("Centre"), TEXT("Size") });
		Place->Inputs[0].Input.Connect(0, Local);
		Place->Inputs[1].Input.Connect(0, Centre);
		Place->Inputs[2].Input.Connect(0, Size);
		auto* Out = Expr<UMaterialExpressionTransform>(M, -400, 700);
		Out->TransformSourceType = TRANSFORMSOURCE_Instance;
		Out->TransformType = TRANSFORM_World;
		Out->Input.Connect(0, Place);

		// The card's own normal, turned to the camera, and how squarely it is seen.
		auto* Card = Custom(M, -700, 950,
			TEXT("float3 n = cross(ddx(Near), ddy(Near));\n")
			TEXT("float l = length(n);\n")
			TEXT("n = l > 0 ? n / l : ToCamera;\n")
			TEXT("float facing = dot(n, ToCamera);\n")
			TEXT("return float4(facing < 0 ? -n : n, abs(facing));"),
			CMOT_Float4, { TEXT("Near"), TEXT("ToCamera") });
		Card->Inputs[0].Input.Connect(0, Near);
		Card->Inputs[1].Input.Connect(0, ToCamera);

		// A ball's normal where the card cuts it: outwards in the card, and towards
		// the camera by what is left. A little up as well, since a crown is lit from above.
		auto* Normal = Custom(M, -100, 800,
			TEXT("float r = length(Place);\n")
			TEXT("float3 out_ = r > 1e-3 ? Out / max(length(Out), 1e-3) * min(r, 1) : 0;\n")
			TEXT("float3 n = out_ + Card.xyz * sqrt(saturate(1 - r * r)) + float3(0, 0, 0.25);\n")
			TEXT("return normalize(n);"),
			CMOT_Float3, { TEXT("Place"), TEXT("Out"), TEXT("Card") });
		Normal->Inputs[0].Input.Connect(0, Place);
		Normal->Inputs[1].Input.Connect(0, Out);
		Normal->Inputs[2].Input.Connect(0, Card);
		UMaterialEditingLibrary::ConnectMaterialProperty(Normal, TEXT(""), MP_Normal);

		// Each tree its own green, from where it stands, and the underside of the
		// crown in its own shade.
		auto* Zero = Expr<UMaterialExpressionConstant3Vector>(M, -1300, 1250);
		Zero->Constant = FLinearColor(0.f, 0.f, 0.f);
		auto* Foot = Expr<UMaterialExpressionTransformPosition>(M, -1000, 1250);
		Foot->TransformSourceType = TRANSFORMPOSSOURCE_Instance;
		Foot->TransformType = TRANSFORMPOSSOURCE_World;
		Foot->Input.Connect(0, Zero);
		auto* Colour = Custom(M, -100, 0,
			TEXT("float a = frac(sin(dot(floor(Foot.xy), float2(0.129898, 0.78233))) * 43758.5453);\n")
			TEXT("float b = frac(a * 7.31 + 0.37);\n")
			TEXT("float3 own = lerp(float3(0.90, 1.0, 0.92), float3(1.12, 1.0, 0.80), a) * lerp(0.86, 1.1, b);\n")
			TEXT("float shade = lerp(0.6, 1.0, smoothstep(-0.8, 0.25, Place.z));\n")
			TEXT("return Leaf.rgb * Tint.rgb * own * shade * Tuft.r;"),
			CMOT_Float3, { TEXT("Leaf"), TEXT("Tint"), TEXT("Foot"), TEXT("Place"), TEXT("Tuft") });
		Colour->Inputs[0].Input.Connect(0, Tex);
		Colour->Inputs[1].Input.Connect(0, Tint);
		Colour->Inputs[2].Input.Connect(0, Foot);
		Colour->Inputs[3].Input.Connect(0, Place);
		// A tuft's own brightness; a card's vertices are white.
		Colour->Inputs[4].Input.Connect(0, Expr<UMaterialExpressionVertexColor>(M, -1300, 1350));
		UMaterialEditingLibrary::ConnectMaterialProperty(Colour, TEXT(""), MP_BaseColor);
		auto* Through = Custom(M, 200, 150, TEXT("return Colour * float3(0.85, 1.0, 0.45);"), CMOT_Float3, { TEXT("Colour") });
		Through->Inputs[0].Input.Connect(0, Colour);
		UMaterialEditingLibrary::ConnectMaterialProperty(Through, TEXT(""), MP_SubsurfaceColor);
		auto* Rough = Expr<UMaterialExpressionConstant>(M, 200, 300);
		Rough->R = 0.8f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Rough, TEXT(""), MP_Roughness);
		auto* Specular = Expr<UMaterialExpressionConstant>(M, 200, 380);
		Specular->R = 0.2f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Specular, TEXT(""), MP_Specular);

		// Thinned out by a pattern that changes every frame, which the anti-aliasing
		// turns into a fade. The shadow keeps the whole card: the light sees it its own way.
		auto* Seen = Custom(M, -100, -300,
			TEXT("float keep = smoothstep(0.1, 0.42, Card.w);\n")
			TEXT("float n = InterleavedGradientNoise(Parameters.SvPosition.xy, View.StateFrameIndexMod8);\n")
			TEXT("return keep > n ? Alpha : 0;"),
			CMOT_Float1, { TEXT("Alpha"), TEXT("Card") });
		Seen->Inputs[0].Input.Connect(4, Tex);
		Seen->Inputs[1].Input.Connect(0, Card);
		auto* Mask = Expr<UMaterialExpressionShadowReplace>(M, 200, -300);
		Mask->Default.Connect(0, Seen);
		Mask->Shadow.Connect(4, Tex);
		UMaterialEditingLibrary::ConnectMaterialProperty(Mask, TEXT(""), MP_OpacityMask);

		// For the shadow, everything above the skirt slides down the light towards it.
		auto* Vertex = Expr<UMaterialExpressionWorldPosition>(M, -1300, 1500);
		Vertex->WorldPositionShaderOffset = WPT_ExcludeAllShaderOffsets;
		auto* VertexLocal = Expr<UMaterialExpressionTransformPosition>(M, -1000, 1500);
		VertexLocal->TransformSourceType = TRANSFORMPOSSOURCE_World;
		VertexLocal->TransformType = TRANSFORMPOSSOURCE_Instance;
		VertexLocal->Input.Connect(0, Vertex);
		auto* UpLocal = Expr<UMaterialExpressionConstant3Vector>(M, -1300, 1650);
		UpLocal->Constant = FLinearColor(0.f, 0.f, 1.f);
		auto* Up = Expr<UMaterialExpressionTransform>(M, -1000, 1650);
		Up->TransformSourceType = TRANSFORMSOURCE_Instance;
		Up->TransformType = TRANSFORM_World;
		Up->Input.Connect(0, UpLocal);
		auto* Light = Expr<UMaterialExpressionCollectionParameter>(M, -1300, 1800);
		Light->Collection = SkyParameters;
		Light->ParameterName = ABW1Sky::ShadowLightParameter;
		Light->ParameterId = SkyParameters->GetParameterId(ABW1Sky::ShadowLightParameter);
		// A tuft's four corners are all at its middle, and move out from there across
		// the line of sight: for the shadow that is the light's, so it faces the light.
		auto* Corner = Expr<UMaterialExpressionTextureCoordinate>(M, -1300, 2000);
		Corner->CoordinateIndex = 1;
		auto* Spread = Custom(M, -700, 1450,
			TEXT("return (ResolvedView.ViewRight * Corner.x + ResolvedView.ViewUp * Corner.y) * length(Up);"),
			CMOT_Float3, { TEXT("Corner"), TEXT("Up") });
		Spread->Inputs[0].Input.Connect(0, Corner);
		Spread->Inputs[1].Input.Connect(0, Up);
		auto* Slide = Custom(M, -700, 1600,
			FString::Printf(
				TEXT("float above = (Local.z - Skirt) * length(Up) + Spread.z;\n")
				TEXT("if (above <= 0 || Light.z <= 0.02) return Spread;\n")
				TEXT("return Spread - Light.xyz * min(%.2f * above / max(Light.z, 0.2), %.1f);"), 1.f - TreeShadowDepth, TreeShadowReach),
			CMOT_Float3, { TEXT("Local"), TEXT("Skirt"), TEXT("Up"), TEXT("Light"), TEXT("Spread") });
		Slide->Inputs[0].Input.Connect(0, VertexLocal);
		Slide->Inputs[1].Input.Connect(0, Skirt);
		Slide->Inputs[2].Input.Connect(0, Up);
		Slide->Inputs[3].Input.Connect(0, Light);
		Slide->Inputs[4].Input.Connect(0, Spread);
		auto* Offset = Expr<UMaterialExpressionShadowReplace>(M, -350, 1500);
		Offset->Default.Connect(0, Spread);
		Offset->Shadow.Connect(0, Slide);
		UMaterialEditingLibrary::ConnectMaterialProperty(Offset, TEXT(""), MP_WorldPositionOffset);

		UMaterialEditingLibrary::RecompileMaterial(M);
		Save(M);
		return M;
	}

	/** One ground material: generated base colour, normal, roughness and height maps. */
	struct FGroundLayer
	{
		/** Files are `<Name>_basecolor.jpg` and so on, in the terrain directory. */
		const TCHAR* Name;
		/** Side of one repeat on the ground, in cm. */
		float Tile;
		/**
		 * How many times larger it is drawn from afar, where the close-up size would
		 * only show its repeat. 1 for what should melt into one colour instead, as
		 * grass does: blown up, its blades are logs.
		 */
		float Far;
		/** Multiplies the base colour, to bring the layers into one palette. */
		FLinearColor Tint;
	};

	/** In texture array order, which the terrain shader relies on. */
	const FGroundLayer GroundLayers[] = {
		{ TEXT("grass_lush"), 350.f, 1.f, FLinearColor(1.25f, 0.83f, 0.90f) },
		{ TEXT("grass_wild"), 450.f, 1.f, FLinearColor(0.42f, 0.56f, 0.44f) },
		{ TEXT("forest_floor"), 400.f, 1.f, FLinearColor(0.40f, 0.62f, 0.90f) },
		{ TEXT("earth"), 500.f, 1.f, FLinearColor(0.64f, 0.51f, 0.37f) },
		{ TEXT("sand_beach"), 600.f, 1.f, FLinearColor(0.33f, 0.27f, 0.215f) },
		{ TEXT("shore_pebbles"), 400.f, 1.f, FLinearColor(1.10f, 1.02f, 0.90f) },
		{ TEXT("scree"), 500.f, 2.7f, FLinearColor(0.34f, 0.30f, 0.26f) },
		{ TEXT("rock_mossy"), 700.f, 1.f, FLinearColor(0.33f, 0.31f, 0.26f) },
		{ TEXT("rock_cliff"), 900.f, 1.f, FLinearColor(1.f, 1.f, 1.f) },
		{ TEXT("rock_crag"), 3200.f, 1.f, FLinearColor(0.44f, 0.385f, 0.31f) },
	};
	enum { FlatLayers = 8, CliffDetail = 8, CliffShape = 9 };
	/** Average brightness of the cliff detail layer, which only lends its light and dark. */
	const float CliffDetailBrightness = 0.30f;

	/** The ground materials as two texture arrays, one slice per layer. */
	struct FGround
	{
		/** Base colour, with height in alpha. */
		UTexture2DArray* Color = nullptr;
		/** Normal x and y, then roughness. */
		UTexture2DArray* Detail = nullptr;
	};

	UTexture2DArray* MakeArray(const FString& PackagePath, const FString& Name, int32 Size, const TArray<uint8>& Bgra, bool bSRGB)
	{
		UTexture2DArray* Tex = NewAsset<UTexture2DArray>(PackagePath, Name);
		Tex->Source.Init(Size, Size, UE_ARRAY_COUNT(GroundLayers), 1, TSF_BGRA8, Bgra.GetData());
		Tex->SRGB = bSRGB;
		Tex->CompressionSettings = TC_BC7;
		Tex->LODGroup = TEXTUREGROUP_World;
		Tex->AddressX = Tex->AddressY = TA_Wrap;
		Tex->PostEditChange();
		Save(Tex);
		return Tex;
	}

	FGround ImportGround(const FString& Dir, const FString& PackagePath)
	{
		FGround Ground;
		TArray<uint8> Color, Detail;
		int32 Size = 0;
		for (const FGroundLayer& Layer : GroundLayers)
		{
			TArray<uint8> Maps[4];
			const TCHAR* Kinds[4] = { TEXT("basecolor"), TEXT("normal"), TEXT("roughness"), TEXT("height") };
			for (int32 K = 0; K < 4; ++K)
			{
				int32 W = 0, H = 0;
				if (!LoadImage(Dir / FString::Printf(TEXT("%s_%s.jpg"), Layer.Name, Kinds[K]), Maps[K], W, H))
				{
					return {};
				}
				if (W != H || (Size != 0 && W != Size))
				{
					UE_LOG(LogBW1Import, Error, TEXT("%s_%s is %dx%d: every terrain map must be the same square size"), Layer.Name, Kinds[K], W, H);
					return {};
				}
				Size = W;
			}
			const int32 Pixels = Size * Size;
			const int32 At = Color.AddUninitialized(Pixels * 4);
			Detail.AddUninitialized(Pixels * 4);
			for (int32 i = 0; i < Pixels; ++i)
			{
				const uint8* Base = &Maps[0][i * 4];
				Color[At + i * 4 + 0] = Base[0];
				Color[At + i * 4 + 1] = Base[1];
				Color[At + i * 4 + 2] = Base[2];
				Color[At + i * 4 + 3] = Maps[3][i * 4 + 1];
				// BGRA: red is normal x, green is normal y, blue is roughness.
				Detail[At + i * 4 + 0] = Maps[2][i * 4 + 1];
				Detail[At + i * 4 + 1] = Maps[1][i * 4 + 1];
				Detail[At + i * 4 + 2] = Maps[1][i * 4 + 2];
				Detail[At + i * 4 + 3] = 255;
			}
		}
		Ground.Color = MakeArray(PackagePath, TEXT("T_GroundColor"), Size, Color, true);
		Ground.Detail = MakeArray(PackagePath, TEXT("T_GroundDetail"), Size, Detail, false);
		return Ground;
	}

	/** A paint map: what grows where, one ground cover per channel. */
	UTexture2D* ImportPaint(const FString& File, const FString& PackagePath, const FString& Name)
	{
		TArray<uint8> Bgra;
		int32 Width = 0, Height = 0;
		if (!LoadImage(File, Bgra, Width, Height))
		{
			return nullptr;
		}
		UTexture2D* Tex = NewAsset<UTexture2D>(PackagePath, Name);
		Tex->Source.Init(Width, Height, 1, 1, TSF_BGRA8, Bgra.GetData());
		Tex->SRGB = false;
		Tex->CompressionSettings = TC_BC7;
		Tex->LODGroup = TEXTUREGROUP_World;
		Tex->AddressX = Tex->AddressY = TA_Clamp;
		Tex->PostEditChange();
		Save(Tex);
		return Tex;
	}

	/** Where the landscape lies, for materials that look things up by world position. */
	struct FLandFrame
	{
		FVector2f Origin = FVector2f::ZeroVector;
		float Extent = 0.f;
		float SeaLevel = 0.f;
	};

	/**
	 * Shared by the terrain shaders: sampling a layer flat on the ground or wrapped
	 * onto a rock face, and deciding what covers the ground at a point.
	 */
	const TCHAR* GroundShaderCommon = TEXT(R"(
struct FBW1Ground
{
	float Dist;

	float Hash(float2 P)
	{
		float3 Q = frac(float3(P.xyx) * 0.1031);
		Q += dot(Q, Q.yzx + 33.33);
		return frac((Q.x + Q.y) * Q.z);
	}

	// Smooth noise, 0 to 1, with features about one unit across.
	float Noise(float2 P)
	{
		float2 I = floor(P), F = frac(P);
		F = F * F * (3 - 2 * F);
		float A = lerp(Hash(I), Hash(I + float2(1, 0)), F.x);
		float B = lerp(Hash(I + float2(0, 1)), Hash(I + float2(1, 1)), F.x);
		return lerp(A, B, F.y);
	}

	float Cloudy(float2 P)
	{
		return Noise(P) * 0.55 + Noise(P * 2.13 + 17.1) * 0.3 + Noise(P * 4.31 + 43.7) * 0.15;
	}

	// One layer at one scale. C: base colour and height. D: tilt along u and v, and roughness.
	void Tap(Texture2DArray Color, Texture2DArray Detail, SamplerState Smp, float2 UV, float2 Dx, float2 Dy, float Layer, out float4 C, out float3 D)
	{
		C = Color.SampleGrad(Smp, float3(UV, Layer), Dx, Dy);
		float4 T = Detail.SampleGrad(Smp, float3(UV, Layer), Dx, Dy);
		D = float3(T.x * 2 - 1, 1 - T.y * 2, T.z);
	}

	// One layer without its repeat: the ground is cut into triangles, and each
	// corner brings the texture from a place of its own (after Mikkelsen's hex tiling).
	void Patch(Texture2DArray Color, Texture2DArray Detail, SamplerState Smp, float2 UV, float2 Dx, float2 Dy, float Layer, out float4 C, out float3 D)
	{
		float2 S = float2(UV.x - 0.57735027 * UV.y, 1.15470054 * UV.y) * 1.8;
		float2 I = floor(S);
		float3 T = float3(frac(S), 0);
		T.z = 1 - T.x - T.y;
		float Up = step(0, -T.z), Sign = 2 * Up - 1;
		float3 Wt = float3(-T.z * Sign, Up - T.y * Sign, Up - T.x * Sign);
		Wt = pow(Wt, 4);
		Wt /= Wt.x + Wt.y + Wt.z;
		float2 Corner[3] = { I + float2(Up, Up), I + float2(Up, 1 - Up), I + float2(1 - Up, Up) };
		C = 0;
		D = 0;
		float Sum = 0;
		for (int i = 0; i < 3; i++)
		{
			if (Wt[i] > 0.02)
			{
				float2 At = frac(sin(float2(dot(Corner[i], float2(127.1, 311.7)), dot(Corner[i], float2(269.5, 183.3)))) * 43758.5453);
				float4 Ci;
				float3 Di;
				Tap(Color, Detail, Smp, UV + At, Dx, Dy, Layer, Ci, Di);
				// Where two meet, the one standing taller shows.
				float B = Wt[i] * (0.15 + Ci.a);
				C += B * Ci;
				D += B * Di;
				Sum += B;
			}
		}
		C /= Sum;
		D /= Sum;
	}

	// A layer laid flat: at its own size up close and, for those that have one,
	// at a larger size from afar.
	void Flat(Texture2DArray Color, Texture2DArray Detail, SamplerState Smp, float2 P, float2 Dx, float2 Dy, float Layer, float Tile, float Big, out float4 C, out float3 D)
	{
		float Far = Big > 1 ? smoothstep(Tile * 10, Tile * 36, Dist) : 0;
		float4 C0 = 0, C1 = 0;
		float3 D0 = 0, D1 = 0;
		if (Far < 1)
		{
			Patch(Color, Detail, Smp, P / Tile, Dx / Tile, Dy / Tile, Layer, C0, D0);
		}
		if (Far > 0)
		{
			Big *= Tile;
			Patch(Color, Detail, Smp, P / Big + 0.37, Dx / Big, Dy / Big, Layer, C1, D1);
		}
		C = lerp(C0, C1, Far);
		D = lerp(D0, D1, Far);
	}

	// A layer wrapped onto a rock face from three sides, so that it does not
	// stretch down a cliff. N: what to add to the surface normal.
	void Faces(Texture2DArray Color, Texture2DArray Detail, SamplerState Smp, float3 Q, float3 Qx, float3 Qy, float3 Nrm, float Layer, out float4 C, out float3 N, out float R)
	{
		float3 B = pow(abs(Nrm), 4);
		B = B / (B.x + B.y + B.z);
		B *= step(0.03, B);
		B = B / (B.x + B.y + B.z);
		float2 S = float2(Nrm.x < 0 ? -1 : 1, Nrm.y < 0 ? -1 : 1);
		float4 T;
		float3 D;
		C = 0;
		N = 0;
		R = 0;
		if (B.x > 0)
		{
			Tap(Color, Detail, Smp, float2(S.x * Q.y, -Q.z), float2(S.x * Qx.y, -Qx.z), float2(S.x * Qy.y, -Qy.z), Layer, T, D);
			C += B.x * T;
			R += B.x * D.z;
			N += B.x * float3(0, S.x * D.x, -D.y);
		}
		if (B.y > 0)
		{
			Tap(Color, Detail, Smp, float2(-S.y * Q.x, -Q.z), float2(-S.y * Qx.x, -Qx.z), float2(-S.y * Qy.x, -Qy.z), Layer, T, D);
			C += B.y * T;
			R += B.y * D.z;
			N += B.y * float3(-S.y * D.x, 0, -D.y);
		}
		if (B.z > 0)
		{
			Tap(Color, Detail, Smp, Q.xy, Qx.xy, Qy.xy, Layer, T, D);
			C += B.z * T;
			R += B.z * D.z;
			N += B.z * float3(D.x, D.y, 0);
		}
	}

	// What the game paints at a point. It paints in 10 m cells: push the borders
	// about, so that they do not show. But not what is drawn on the land.
	void Paints(Texture2D Paint0, SamplerState Smp0, Texture2D Paint1, SamplerState Smp1, float2 P, float2 Origin, float Extent, out float4 A, out float4 B)
	{
		float2 Warp = float2(Noise(P / 900 + 3.1), Noise(P / 900 + 71.7)) - 0.5;
		Warp += 0.4 * (float2(Noise(P / 260 + 11.3), Noise(P / 260 + 47.9)) - 0.5);
		float2 UV = (P - Origin) / Extent;
		float2 Warped = UV + Warp * 900 / Extent;
		A = Paint0.SampleLevel(Smp0, Warped, 0);
		B = Paint1.SampleLevel(Smp1, Warped, 0);
		B.b = Paint1.SampleLevel(Smp1, UV, 0).b;
	}

	// How much of each cover lies at a point. W: grass, wild grass, forest floor,
	// earth, sand, shingle, scree, mossy slabs, then cliff. They add up to one.
	void Covers(float3 WorldPos, float3 Nrm, float4 PaintA, float4 PaintB, float Sea, out float W[9])
	{
		float2 P = WorldPos.xy;
		float Slope = degrees(acos(clamp(Nrm.z, -1, 1)));
		float Broad = Cloudy(P / 4200);
		float Fine = Cloudy(P / 700 + 19.3);
		float Above = WorldPos.z - Sea;
		float Rock = PaintB.r;

		// Bare rock where it is too steep for soil to hold. Ground the game paints
		// as rock gives way sooner.
		float CliffAt = lerp(42, 30, Rock) + (Broad - 0.5) * 10;
		float Cliff = smoothstep(CliffAt - 5, CliffAt + 5, Slope + (Fine - 0.5) * 8);
		// Under the cliffs, what has fallen off them.
		float Loose = 0.7 * smoothstep(CliffAt - 16, CliffAt - 5, Slope + (Fine - 0.5) * 14);
		// Rock the game paints on gentler ground: slabs breaking through the turf,
		// more of them the steeper it is.
		float Slabs = Rock * smoothstep(0.3, 0.6, 0.38 + 0.5 * smoothstep(6, 24, Slope) + (Fine - 0.5) * 1.8);

		// Meadows turn rougher in patches and on hillsides.
		float Rough = saturate(0.2 + 0.6 * smoothstep(0.38, 0.62, Broad + (Fine - 0.5) * 0.5) + 0.6 * smoothstep(10, 26, Slope));
		// Sand is for beaches: the pale ground the game paints inland is trodden earth.
		float Beach = 1 - smoothstep(300, 700, Above + (Broad - 0.5) * 300);
		// Shingle under the water and at its edge.
		float Shingle = 0.9 * (1 - smoothstep(-15, 12, Above + (Fine - 0.5) * 16));

		// Here and there the turf is worn through to the earth.
		float Bare = 0.75 * smoothstep(0.63, 0.71, 0.55 * Cloudy(P / 1300 + 77.1) + 0.3 * Noise(P / 210 + 5.5) + 0.15 * Noise(P / 60 + 8.1));

		float Soil = (1 - Loose) * (1 - Shingle) * (1 - Cliff);
		float Lush = PaintA.r * (1 - Rough), Wild = PaintA.g + PaintA.r * Rough + Rock - Slabs;
		W[0] = Lush * (1 - Bare) * Soil;
		W[1] = Wild * (1 - Bare) * Soil;
		W[2] = PaintA.b * Soil;
		W[3] = (PaintA.a + PaintB.b + PaintB.g * (1 - Beach) + (Lush + Wild) * Bare) * Soil;
		W[4] = PaintB.g * Beach * Soil;
		W[5] = Shingle * (1 - Cliff);
		W[6] = Loose * (1 - Shingle) * (1 - Cliff);
		W[7] = Slabs * Soil;
		W[8] = Cliff;
	}
};
)");

	/** Base colour, normal and roughness of the ground. */
	const TCHAR* GroundShader = TEXT(R"(
FBW1Ground G;
G.Dist = length(WorldPos - CamPos);

#if USE_ANALYTIC_DERIVATIVES
float3 Wx = Parameters.WorldPosition_DDX, Wy = Parameters.WorldPosition_DDY;
#else
float3 Wx = ddx(WorldPos), Wy = ddy(WorldPos);
#endif
float3 Nrm = normalize(VertexNormal);
float2 P = WorldPos.xy;
float4 PaintA, PaintB;
G.Paints(Paint0, Paint0Sampler, Paint1, Paint1Sampler, P, float2(ORIGIN), EXTENT, PaintA, PaintB);

float W[9];
G.Covers(WorldPos, Nrm, PaintA, PaintB, SEA, W);
float Chalk = PaintB.b * (1 - W[8]);

static const float Tile[8] = { TILES };
static const float Far[8] = { FARS };
static const float3 Tint[10] = { TINTS };
float4 C[9];
float3 N[9];
float R[9];
for (int i = 0; i < 8; i++)
{
	C[i] = 0;
	N[i] = 0;
	R[i] = 0;
	if (W[i] > 0.004)
	{
		float3 D;
		G.Flat(ColorMaps, DetailMaps, ColorMapsSampler, P, Wx.xy, Wy.xy, i, Tile[i], Far[i], C[i], D);
		C[i].rgb *= Tint[i];
		N[i] = float3(D.xy, 0);
		R[i] = D.z;
	}
}
C[8] = 0;
N[8] = 0;
R[8] = 0;
if (W[8] > 0.004)
{
	// The shape of the cliff from one layer, large; its grain from another, close up.
	float4 Shape, Grain = float4(GRAINMEAN, GRAINMEAN, GRAINMEAN, 0.5);
	float3 ShapeN, GrainN = 0;
	float ShapeR, GrainR = 0.6;
	G.Faces(ColorMaps, DetailMaps, ColorMapsSampler, WorldPos / SHAPETILE, Wx / SHAPETILE, Wy / SHAPETILE, Nrm, 9, Shape, ShapeN, ShapeR);
	float Near = 1 - smoothstep(4000, 18000, G.Dist);
	if (Near > 0)
	{
		G.Faces(ColorMaps, DetailMaps, ColorMapsSampler, WorldPos / GRAINTILE, Wx / GRAINTILE, Wy / GRAINTILE, Nrm, 8, Grain, GrainN, GrainR);
	}
	float GrainLight = dot(Grain.rgb, float3(0.3, 0.59, 0.11)) / GRAINMEAN;
	// Rock lies in beds, tilted a little, some darker than others.
	float Bed = WorldPos.z + dot(P, float2(0.32, 0.18)) + (G.Cloudy(P / 2500 + 31.9) - 0.5) * 1100;
	float Strata = 0.6 * G.Noise(float2(Bed / 140, 3.7)) + 0.4 * G.Noise(float2(Bed / 43, 9.1));
	C[8].rgb = Shape.rgb * Tint[9] * lerp(1, GrainLight, 0.8 * Near) * lerp(0.62, 1.18, Strata);
	C[8].a = lerp(Shape.a, 0.65 * Shape.a + 0.35 * Grain.a, Near);
	N[8] = ShapeN + GrainN * Near;
	// Moss and turf take hold wherever the rock offers a level spot.
	float Ledge = normalize(Nrm + N[8]).z + (G.Cloudy(P / 700 + 19.3) - 0.5) * 0.3;
	float Moss = 0.85 * smoothstep(0.74, 0.9, Ledge);
	C[8].rgb = lerp(C[8].rgb, float3(0.075, 0.088, 0.032) * (0.5 + Grain.a), Moss);
	R[8] = lerp(ShapeR, GrainR, 0.5 * Near);
}

// Where covers meet, the one standing taller shows: grass between stones, not a fade.
float Top = 0;
for (int j = 0; j < 9; j++)
{
	W[j] = W[j] > 0.004 ? W[j] + C[j].a * saturate(W[j] * 4) : 0;
	Top = max(Top, W[j]);
}
float Sum = 0;
float3 Col = 0, Tilt = 0;
float Rough = 0, Height = 0;
for (int k = 0; k < 9; k++)
{
	float B = max(W[k] - (Top - 0.22), 0);
	Sum += B;
	Col += B * C[k].rgb;
	Tilt += B * N[k];
	Rough += B * R[k];
	Height += B * C[k].a;
}
Sum = max(Sum, 1e-4);
Col /= Sum;
Tilt /= Sum;
Rough /= Sum;
Height /= Sum;

// White drawings on the land.
Col = lerp(Col, float3(0.74, 0.72, 0.66) * (0.7 + 0.5 * Height), Chalk);
// No two meadows quite the same colour, and hollows darker than what stands proud.
float Drift = G.Cloudy(P / 9000 + 7.7), Mottle = G.Cloudy(P / 1100 + 3.3), Clump = G.Noise(P / 230 + 9.9);
Col *= lerp(0.84, 1.14, Drift) * lerp(0.78, 1.2, Mottle) * lerp(0.93, 1.06, Clump) * lerp(0.70, 1.08, Height);
// Wet at the waterline.
float Wet = 1 - smoothstep(-5, 18, WorldPos.z - SEA + (G.Cloudy(P / 700 + 19.3) - 0.5) * 16);
Col *= lerp(1, 0.7, Wet);
Rough = lerp(Rough, 0.35, 0.7 * Wet);

Normal = normalize(Nrm + Tilt * 1.0);
Roughness = Rough;
return Col;
)");

	/** One corner of a triangle. */
	struct FCorner
	{
		FVector3f Position;
		FVector3f Normal;
		FVector2f UV;
	};

	/** A static mesh from loose triangles, three corners each. */
	UStaticMesh* MakeMesh(const FString& PackagePath, const FString& Name, const TArray<FCorner>& Corners, UMaterialInterface* Material, bool bNanite)
	{
		FMeshDescription MD;
		FStaticMeshAttributes Attrs(MD);
		Attrs.Register();
		TVertexAttributesRef<FVector3f> Positions = Attrs.GetVertexPositions();
		TVertexInstanceAttributesRef<FVector3f> Normals = Attrs.GetVertexInstanceNormals();
		TVertexInstanceAttributesRef<FVector2f> UVs = Attrs.GetVertexInstanceUVs();
		UVs.SetNumChannels(1);
		const FPolygonGroupID Group = MD.CreatePolygonGroup();
		Attrs.GetPolygonGroupMaterialSlotNames()[Group] = TEXT("Slot0");
		for (int32 i = 0; i + 2 < Corners.Num(); i += 3)
		{
			FVertexInstanceID Ids[3];
			for (int32 K = 0; K < 3; ++K)
			{
				const FVertexID Vid = MD.CreateVertex();
				Positions[Vid] = Corners[i + K].Position;
				Ids[K] = MD.CreateVertexInstance(Vid);
				Normals[Ids[K]] = Corners[i + K].Normal;
				UVs.Set(Ids[K], 0, Corners[i + K].UV);
			}
			MD.CreateTriangle(Group, { Ids[0], Ids[1], Ids[2] });
		}
		UStaticMesh* SM = NewAsset<UStaticMesh>(PackagePath, Name);
		SM->GetStaticMaterials().Add(FStaticMaterial(Material, TEXT("Slot0"), TEXT("Slot0")));
		FStaticMeshSourceModel& Src = SM->AddSourceModel();
		Src.BuildSettings.bRecomputeNormals = false;
		Src.BuildSettings.bRecomputeTangents = true;
		Src.BuildSettings.bGenerateLightmapUVs = false;
		SM->CreateMeshDescription(0, MoveTemp(MD));
		SM->CommitMeshDescription(0);
		FMeshNaniteSettings Nanite = SM->GetNaniteSettings();
		Nanite.bEnabled = bNanite;
		SM->SetNaniteSettings(Nanite);
		SM->Build(/*bInSilent=*/true);
		SM->PostEditChange();
		Save(SM);
		return SM;
	}

	/**
	 * A tuft of grass: blades as triangles, leaning out from the middle. The
	 * texture coordinate runs from 0 at the root of a blade to 1 at its tip, and
	 * across from one blade to the next.
	 */
	UStaticMesh* MakeTuft(const FString& PackagePath, UMaterialInterface* Material)
	{
		FRandomStream Rand(7);
		TArray<FCorner> Corners;
		const int32 Blades = 26, Segments = 3;
		for (int32 B = 0; B < Blades; ++B)
		{
			const float Angle = Rand.FRandRange(0.f, UE_TWO_PI);
			const FVector3f Out(FMath::Cos(Angle), FMath::Sin(Angle), 0.f);
			const FVector3f Foot = Out * Rand.FRandRange(0.f, 16.f);
			const float Turn = Angle + Rand.FRandRange(-1.2f, 1.2f);
			const FVector3f Lean(FMath::Cos(Turn), FMath::Sin(Turn), 0.f);
			const FVector3f Across = FVector3f(-Lean.Y, Lean.X, 0.f) * Rand.FRandRange(1.6f, 2.8f);
			const float Height = Rand.FRandRange(28.f, 62.f), Droop = Rand.FRandRange(0.2f, 0.75f);
			// Lit as the ground is, mostly: blade normals would only make noise.
			const FVector3f Normal = (FVector3f(0.f, 0.f, 1.f) + Lean * 0.35f).GetSafeNormal();
			const float U = float(B) / Blades;
			auto At = [&](int32 Level, float Side)
			{
				const float T = float(Level) / Segments;
				const FVector3f Spine = Foot + FVector3f(0.f, 0.f, Height * T * (1.f - 0.3f * Droop * T)) + Lean * (Height * Droop * T * T);
				return FCorner{ Spine + Across * (Side * (1.f - T)), Normal, FVector2f(U, T) };
			};
			for (int32 L = 0; L < Segments; ++L)
			{
				Corners.Append({ At(L, -1.f), At(L, 1.f), At(L + 1, 1.f) });
				if (L + 1 < Segments)
				{
					Corners.Append({ At(L, -1.f), At(L + 1, 1.f), At(L + 1, -1.f) });
				}
			}
		}
		return MakeMesh(PackagePath, TEXT("SM_Tuft"), Corners, Material, false);
	}

	/**
	 * A boulder: a ball cut flat by planes at random, about a metre across, with a
	 * third of it below the origin, to sit in the ground.
	 */
	UStaticMesh* MakeBoulder(const FString& PackagePath, int32 Seed, UMaterialInterface* Material)
	{
		FRandomStream Rand(Seed);
		// A ball of triangles: an icosahedron, each face split in four a few times.
		const float G = (1.f + FMath::Sqrt(5.f)) / 2.f;
		TArray<FVector3f> Points = {
			{ -1, G, 0 }, { 1, G, 0 }, { -1, -G, 0 }, { 1, -G, 0 }, { 0, -1, G }, { 0, 1, G },
			{ 0, -1, -G }, { 0, 1, -G }, { G, 0, -1 }, { G, 0, 1 }, { -G, 0, -1 }, { -G, 0, 1 } };
		TArray<FIntVector> Faces = {
			{ 0, 11, 5 }, { 0, 5, 1 }, { 0, 1, 7 }, { 0, 7, 10 }, { 0, 10, 11 }, { 1, 5, 9 }, { 5, 11, 4 }, { 11, 10, 2 }, { 10, 7, 6 }, { 7, 1, 8 },
			{ 3, 9, 4 }, { 3, 4, 2 }, { 3, 2, 6 }, { 3, 6, 8 }, { 3, 8, 9 }, { 4, 9, 5 }, { 2, 4, 11 }, { 6, 2, 10 }, { 8, 6, 7 }, { 9, 8, 1 } };
		for (int32 Pass = 0; Pass < 3; ++Pass)
		{
			TMap<uint64, int32> Middles;
			auto Middle = [&](int32 A, int32 B)
			{
				const uint64 Key = (uint64(FMath::Min(A, B)) << 32) | uint64(FMath::Max(A, B));
				if (const int32* Found = Middles.Find(Key))
				{
					return *Found;
				}
				return Middles.Add(Key, Points.Add((Points[A] + Points[B]) * 0.5f));
			};
			TArray<FIntVector> Split;
			for (const FIntVector& F : Faces)
			{
				const int32 A = Middle(F.X, F.Y), B = Middle(F.Y, F.Z), C = Middle(F.Z, F.X);
				Split.Append({ { F.X, A, C }, { F.Y, B, A }, { F.Z, C, B }, { A, B, C } });
			}
			Faces = MoveTemp(Split);
		}
		struct FCut { FVector3f Normal; float Distance; };
		TArray<FCut> Cuts;
		for (int32 i = 0; i < 16; ++i)
		{
			Cuts.Add({ FVector3f(Rand.GetUnitVector()), Rand.FRandRange(0.7f, 1.f) });
		}
		const FVector3f Shape(Rand.FRandRange(0.8f, 1.2f), Rand.FRandRange(0.8f, 1.2f), Rand.FRandRange(0.55f, 0.8f));
		for (FVector3f& P : Points)
		{
			const FVector3f Dir = P.GetSafeNormal();
			float Reach = 1.1f;
			for (const FCut& Cut : Cuts)
			{
				const float Facing = Dir | Cut.Normal;
				if (Facing > 0.05f)
				{
					Reach = FMath::Min(Reach, Cut.Distance / Facing);
				}
			}
			P = Dir * (Reach * 50.f) * Shape + FVector3f(0.f, 0.f, 12.f);
		}
		TArray<FCorner> Corners;
		for (const FIntVector& F : Faces)
		{
			const FVector3f A = Points[F.X], B = Points[F.Y], C = Points[F.Z];
			// Unreal's triangles wind the other way from the ball's.
			const FVector3f Normal = ((B - A) ^ (C - A)).GetSafeNormal();
			Corners.Append({ { A, Normal, FVector2f::ZeroVector }, { C, Normal, FVector2f::ZeroVector }, { B, Normal, FVector2f::ZeroVector } });
		}
		return MakeMesh(PackagePath, FString::Printf(TEXT("SM_Boulder%d"), Seed), Corners, Material, true);
	}

	/** Grass blades: darker at the root, and no two tufts quite the same green. */
	UMaterial* MakeTuftMaterial(const FString& PackagePath)
	{
		UMaterial* M = NewAsset<UMaterial>(PackagePath, TEXT("M_Tuft"));
		M->TwoSided = true;
		M->bUsedWithInstancedStaticMeshes = true;
		M->SetShadingModel(MSM_TwoSidedFoliage);
		// Lit from above whichever side of a blade shows, as the ground under it is.
		M->bTangentSpaceNormal = false;
		auto* Up = Expr<UMaterialExpressionConstant3Vector>(M, -400, -150);
		Up->Constant = FLinearColor(0.f, 0.f, 1.f);
		UMaterialEditingLibrary::ConnectMaterialProperty(Up, TEXT(""), MP_Normal);
		auto* WorldPos = Expr<UMaterialExpressionWorldPosition>(M, -900, 0);
		auto* UV = Expr<UMaterialExpressionTextureCoordinate>(M, -900, 150);
		auto* Random = Expr<UMaterialExpressionPerInstanceRandom>(M, -900, 300);
		auto* Time = Expr<UMaterialExpressionTime>(M, -900, 450);
		// The ground's own drift of colour, so that the tufts belong to their meadow.
		auto* Colour = Custom(M, -400, 0, FString(GroundShaderCommon) + TEXT(R"(
FBW1Ground G;
G.Dist = 0;
float2 P = WorldPos.xy;
float3 Blade = lerp(float3(0.026, 0.036, 0.010), float3(0.105, 0.125, 0.034), UV.y * UV.y);
Blade = lerp(Blade, Blade * float3(1.5, 1.2, 0.9), saturate(Random * 1.6 - 0.9) * UV.y);
Blade *= lerp(0.8, 1.2, frac(Random * 7.3 + UV.x * 3.1));
return Blade * lerp(0.84, 1.14, G.Cloudy(P / 9000 + 7.7)) * lerp(0.78, 1.2, G.Cloudy(P / 1100 + 3.3));
)"), CMOT_Float3, { TEXT("WorldPos"), TEXT("UV"), TEXT("Random") });
		Colour->Inputs[0].Input.Connect(0, WorldPos);
		Colour->Inputs[1].Input.Connect(0, UV);
		Colour->Inputs[2].Input.Connect(0, Random);
		UMaterialEditingLibrary::ConnectMaterialProperty(Colour, TEXT(""), MP_BaseColor);
		auto* Through = Expr<UMaterialExpressionMultiply>(M, -100, 150);
		Through->A.Connect(0, Colour);
		Through->ConstB = 0.6f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Through, TEXT(""), MP_SubsurfaceColor);
		auto* Rough = Expr<UMaterialExpressionConstant>(M, -400, 300);
		Rough->R = 0.75f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Rough, TEXT(""), MP_Roughness);
		auto* Specular = Expr<UMaterialExpressionConstant>(M, -400, 400);
		Specular->R = 0.2f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Specular, TEXT(""), MP_Specular);
		// A breeze: the tips sway, the roots stay put.
		auto* Sway = Custom(M, -400, 550, TEXT(R"(
float Phase = Time * 1.6 + WorldPos.x * 0.011 + WorldPos.y * 0.014;
float Bend = UV.y * UV.y * 2.5;
return float3(sin(Phase) + 0.4 * sin(Phase * 2.7 + 1.3), cos(Phase * 0.8) + 0.4 * sin(Phase * 3.1), 0) * Bend;
)"), CMOT_Float3, { TEXT("WorldPos"), TEXT("UV"), TEXT("Time") });
		Sway->Inputs[0].Input.Connect(0, WorldPos);
		Sway->Inputs[1].Input.Connect(0, UV);
		Sway->Inputs[2].Input.Connect(0, Time);
		UMaterialEditingLibrary::ConnectMaterialProperty(Sway, TEXT(""), MP_WorldPositionOffset);
		UMaterialEditingLibrary::RecompileMaterial(M);
		Save(M);
		return M;
	}

	/** Boulders: the rock of the cliffs, wrapped on from three sides, mossy on top. */
	UMaterial* MakeBoulderMaterial(const FString& PackagePath, const FGround& Ground)
	{
		UMaterial* M = NewAsset<UMaterial>(PackagePath, TEXT("M_Boulder"));
		M->bUsedWithInstancedStaticMeshes = true;
		M->bUsedWithNanite = true;
		M->bTangentSpaceNormal = false;
		auto* WorldPos = Expr<UMaterialExpressionWorldPosition>(M, -900, -200);
		auto* VertexNormal = Expr<UMaterialExpressionVertexNormalWS>(M, -900, -100);
		auto* ColorMaps = Expr<UMaterialExpressionTextureObjectParameter>(M, -900, 100);
		ColorMaps->ParameterName = TEXT("GroundColor");
		ColorMaps->Texture = Ground.Color;
		ColorMaps->SamplerType = SAMPLERTYPE_Color;
		auto* DetailMaps = Expr<UMaterialExpressionTextureObjectParameter>(M, -900, 300);
		DetailMaps->ParameterName = TEXT("GroundDetail");
		DetailMaps->Texture = Ground.Detail;
		DetailMaps->SamplerType = SAMPLERTYPE_LinearColor;
		FString Code = FString(GroundShaderCommon) + TEXT(R"(
FBW1Ground G;
G.Dist = 0;
#if USE_ANALYTIC_DERIVATIVES
float3 Wx = Parameters.WorldPosition_DDX, Wy = Parameters.WorldPosition_DDY;
#else
float3 Wx = ddx(WorldPos), Wy = ddy(WorldPos);
#endif
float3 Nrm = normalize(VertexNormal);
float4 Shape, Grain;
float3 ShapeN, GrainN;
float ShapeR, GrainR;
G.Faces(ColorMaps, DetailMaps, ColorMapsSampler, WorldPos / 800 + 0.31, Wx / 800, Wy / 800, Nrm, 9, Shape, ShapeN, ShapeR);
G.Faces(ColorMaps, DetailMaps, ColorMapsSampler, WorldPos / 240, Wx / 240, Wy / 240, Nrm, 8, Grain, GrainN, GrainR);
float3 Col = Shape.rgb * float3(TINT) * lerp(1, dot(Grain.rgb, float3(0.3, 0.59, 0.11)) / GRAINMEAN, 0.7);
Normal = normalize(Nrm + 0.7 * ShapeN + GrainN);
float Moss = 0.8 * smoothstep(0.6, 0.9, Normal.z + (G.Cloudy(WorldPos.xy / 300 + 19.3) - 0.5) * 0.5);
Col = lerp(Col, float3(0.075, 0.088, 0.032) * (0.5 + Grain.a), Moss);
Roughness = lerp(ShapeR, GrainR, 0.5);
return Col * lerp(0.75, 1.1, Grain.a);
)");
		const FLinearColor Tint = GroundLayers[CliffShape].Tint;
		Code.ReplaceInline(TEXT("TINT"), *FString::Printf(TEXT("%.3f, %.3f, %.3f"), Tint.R, Tint.G, Tint.B), ESearchCase::CaseSensitive);
		Code.ReplaceInline(TEXT("GRAINMEAN"), *FString::Printf(TEXT("%.4f"), CliffDetailBrightness), ESearchCase::CaseSensitive);
		auto* Surface = Custom(M, -350, 0, Code, CMOT_Float3, { TEXT("WorldPos"), TEXT("VertexNormal"), TEXT("ColorMaps"), TEXT("DetailMaps") });
		UMaterialExpression* const Inputs[] = { WorldPos, VertexNormal, ColorMaps, DetailMaps };
		for (int32 i = 0; i < UE_ARRAY_COUNT(Inputs); ++i)
		{
			Surface->Inputs[i].Input.Connect(0, Inputs[i]);
		}
		Surface->AdditionalOutputs.Add({ TEXT("Normal"), CMOT_Float3 });
		Surface->AdditionalOutputs.Add({ TEXT("Roughness"), CMOT_Float1 });
		Surface->RebuildOutputs();
		UMaterialEditingLibrary::ConnectMaterialProperty(Surface, TEXT(""), MP_BaseColor);
		UMaterialEditingLibrary::ConnectMaterialProperty(Surface, TEXT("Normal"), MP_Normal);
		UMaterialEditingLibrary::ConnectMaterialProperty(Surface, TEXT("Roughness"), MP_Roughness);
		UMaterialEditingLibrary::RecompileMaterial(M);
		Save(M);
		return M;
	}

	/** What the landscape scatters over itself, and where the terrain material says how much. */
	struct FScatter
	{
		ULandscapeGrassType* Tufts = nullptr;
		ULandscapeGrassType* Stones = nullptr;
	};

	FScatter MakeScatter(const FString& PackagePath, const FGround& Ground)
	{
		UStaticMesh* Tuft = MakeTuft(PackagePath, MakeTuftMaterial(PackagePath));
		UMaterial* Rock = MakeBoulderMaterial(PackagePath, Ground);

		FScatter Scatter;
		Scatter.Tufts = NewAsset<ULandscapeGrassType>(PackagePath, TEXT("GT_Tufts"));
		{
			FGrassVariety& V = Scatter.Tufts->GrassVarieties.AddDefaulted_GetRef();
			V.GrassMesh = Tuft;
			// Per 10 m by 10 m. Tufts are for close up: from afar the ground's own grass does.
			V.GrassDensity = FPerPlatformFloat(450.f);
			V.GrassDensityQuality.Default = 450.f;
			V.bUseGrid = true;
			V.PlacementJitter = 1.f;
			V.StartCullDistance = FPerPlatformInt(3000);
			V.StartCullDistanceQuality.Default = 3000;
			V.EndCullDistance = FPerPlatformInt(4200);
			V.EndCullDistanceQuality.Default = 4200;
			V.Scaling = EGrassScaling::Uniform;
			V.ScaleX = FFloatInterval(0.7f, 1.7f);
			V.RandomRotation = true;
			V.AlignToSurface = true;
			V.bUseLandscapeLightmap = false;
			V.bCastDynamicShadow = false;
			V.bCastContactShadow = false;
			V.bAffectDistanceFieldLighting = false;
		}
		Scatter.Tufts->PostEditChange();
		Save(Scatter.Tufts);

		Scatter.Stones = NewAsset<ULandscapeGrassType>(PackagePath, TEXT("GT_Stones"));
		for (int32 Seed = 1; Seed <= 3; ++Seed)
		{
			FGrassVariety& V = Scatter.Stones->GrassVarieties.AddDefaulted_GetRef();
			V.GrassMesh = MakeBoulder(PackagePath, Seed, Rock);
			// Many small stones and, with the third shape, a few big ones.
			const bool bBig = Seed == 3;
			V.GrassDensity = FPerPlatformFloat(bBig ? 0.8f : 10.f);
			V.GrassDensityQuality.Default = V.GrassDensity.Default;
			V.bUseGrid = true;
			V.PlacementJitter = 1.f;
			V.StartCullDistance = FPerPlatformInt(bBig ? 80000 : 40000);
			V.StartCullDistanceQuality.Default = V.StartCullDistance.Default;
			V.EndCullDistance = FPerPlatformInt(bBig ? 100000 : 50000);
			V.EndCullDistanceQuality.Default = V.EndCullDistance.Default;
			V.Scaling = EGrassScaling::Uniform;
			V.ScaleX = bBig ? FFloatInterval(1.6f, 4.f) : FFloatInterval(0.35f, 1.5f);
			V.RandomRotation = true;
			V.AlignToSurface = true;
			V.bUseLandscapeLightmap = false;
			V.bCastDynamicShadow = true;
		}
		Scatter.Stones->PostEditChange();
		Save(Scatter.Stones);
		return Scatter;
	}

	/**
	 * How thickly the scatter lies: tufts, then stones. The pass that draws this
	 * has no world position to go by, so the place comes from the landscape's own
	 * coordinates, and its height and slope from the height texture.
	 */
	const TCHAR* ScatterShader = TEXT(R"(
FBW1Ground G;
G.Dist = 0;
float2 At = (LandUV * (SIZE - 1) + 0.5) / SIZE;
float2 Texel = float2(1.0 / SIZE, 0);
float East = Heights.SampleLevel(HeightsSampler, At + Texel.xy, 0).r - Heights.SampleLevel(HeightsSampler, At - Texel.xy, 0).r;
float North = Heights.SampleLevel(HeightsSampler, At + Texel.yx, 0).r - Heights.SampleLevel(HeightsSampler, At - Texel.yx, 0).r;
float3 Nrm = normalize(float3(-East, -North, 2 * SPACING));
float3 Pos = float3(float2(ORIGIN) + LandUV * EXTENT, Heights.SampleLevel(HeightsSampler, At, 0).r);
float4 PaintA, PaintB;
G.Paints(Paint0, Paint0Sampler, Paint1, Paint1Sampler, Pos.xy, float2(ORIGIN), EXTENT, PaintA, PaintB);
float W[9];
G.Covers(Pos, Nrm, PaintA, PaintB, SEA, W);
float Above = Pos.z - SEA;
float Tufts = (W[0] + W[1] + 0.3 * W[2]) * (1 - PaintB.b) * smoothstep(5, 40, Above);
// Stones lie where they can come to rest, and few of them out in the water.
float Slope = degrees(acos(Nrm.z));
float Stones = W[6] + 0.5 * W[7] + 0.1 * W[5] + 0.03 * (W[0] + W[1] + W[2] + W[3]);
Stones *= smoothstep(-70, -10, Above) * (1 - smoothstep(26, 36, Slope));
return saturate(float2(Tufts, Stones));
)");

	/**
	 * Landscape material: ground covers painted by the game's own land textures and
	 * by the lie of the land, each drawn with a generated material.
	 */
	UMaterial* MakeTerrainMaterial(const FString& PackagePath, const FGround& Ground, UTexture2D* Paint0, UTexture2D* Paint1, const FHeights& Heights, const FLandFrame& Frame, const FScatter& Scatter)
	{
		UMaterial* M = NewAsset<UMaterial>(PackagePath, TEXT("M_Terrain"));
		M->bUsedWithNanite = true;
		M->bTangentSpaceNormal = false;

		auto* WorldPos = Expr<UMaterialExpressionWorldPosition>(M, -900, -200);
		auto* VertexNormal = Expr<UMaterialExpressionVertexNormalWS>(M, -900, -100);
		auto* CamPos = Expr<UMaterialExpressionCameraPositionWS>(M, -900, 0);
		auto Texture = [M](const TCHAR* Name, UTexture* Tex, EMaterialSamplerType Type, int32 Y)
		{
			auto* T = Expr<UMaterialExpressionTextureObjectParameter>(M, -900, Y);
			T->ParameterName = Name;
			T->Texture = Tex;
			T->SamplerType = Type;
			return T;
		};
		auto* PaintA = Texture(TEXT("Paint0"), Paint0, SAMPLERTYPE_LinearColor, 100);
		auto* PaintB = Texture(TEXT("Paint1"), Paint1, SAMPLERTYPE_LinearColor, 300);
		auto* ColorMaps = Texture(TEXT("GroundColor"), Ground.Color, SAMPLERTYPE_Color, 500);
		auto* DetailMaps = Texture(TEXT("GroundDetail"), Ground.Detail, SAMPLERTYPE_LinearColor, 700);

		FString Tiles, Fars, Tints;
		for (int32 i = 0; i < UE_ARRAY_COUNT(GroundLayers); ++i)
		{
			const FGroundLayer& L = GroundLayers[i];
			if (i < FlatLayers)
			{
				Tiles += FString::Printf(TEXT("%s%.1f"), i ? TEXT(", ") : TEXT(""), L.Tile);
				Fars += FString::Printf(TEXT("%s%.2f"), i ? TEXT(", ") : TEXT(""), L.Far);
			}
			Tints += FString::Printf(TEXT("%sfloat3(%.3f, %.3f, %.3f)"), i ? TEXT(", ") : TEXT(""), L.Tint.R, L.Tint.G, L.Tint.B);
		}
		auto Framed = [&Frame, &Heights](FString Code)
		{
			Code.ReplaceInline(TEXT("SIZE"), *FString::Printf(TEXT("%d.0"), Heights.Size), ESearchCase::CaseSensitive);
			Code.ReplaceInline(TEXT("SPACING"), *FString::Printf(TEXT("%.2f"), Heights.Spacing), ESearchCase::CaseSensitive);
			Code.ReplaceInline(TEXT("ORIGIN"), *FString::Printf(TEXT("%.1f, %.1f"), Frame.Origin.X, Frame.Origin.Y), ESearchCase::CaseSensitive);
			Code.ReplaceInline(TEXT("EXTENT"), *FString::Printf(TEXT("%.1f"), Frame.Extent), ESearchCase::CaseSensitive);
			Code.ReplaceInline(TEXT("SEA"), *FString::Printf(TEXT("%.2f"), Frame.SeaLevel), ESearchCase::CaseSensitive);
			return Code;
		};
		FString Code = Framed(FString(GroundShaderCommon) + GroundShader);
		Code.ReplaceInline(TEXT("TILES"), *Tiles, ESearchCase::CaseSensitive);
		Code.ReplaceInline(TEXT("FARS"), *Fars, ESearchCase::CaseSensitive);
		Code.ReplaceInline(TEXT("TINTS"), *Tints, ESearchCase::CaseSensitive);
		Code.ReplaceInline(TEXT("SHAPETILE"), *FString::Printf(TEXT("%.1f"), GroundLayers[CliffShape].Tile), ESearchCase::CaseSensitive);
		Code.ReplaceInline(TEXT("GRAINTILE"), *FString::Printf(TEXT("%.1f"), GroundLayers[CliffDetail].Tile), ESearchCase::CaseSensitive);
		Code.ReplaceInline(TEXT("GRAINMEAN"), *FString::Printf(TEXT("%.4f"), CliffDetailBrightness), ESearchCase::CaseSensitive);

		auto* Surface = Custom(M, -350, 0, Code, CMOT_Float3,
			{ TEXT("WorldPos"), TEXT("VertexNormal"), TEXT("CamPos"), TEXT("Paint0"), TEXT("Paint1"), TEXT("ColorMaps"), TEXT("DetailMaps") });
		UMaterialExpression* const Inputs[] = { WorldPos, VertexNormal, CamPos, PaintA, PaintB, ColorMaps, DetailMaps };
		for (int32 i = 0; i < UE_ARRAY_COUNT(Inputs); ++i)
		{
			Surface->Inputs[i].Input.Connect(0, Inputs[i]);
		}
		Surface->AdditionalOutputs.Add({ TEXT("Normal"), CMOT_Float3 });
		Surface->AdditionalOutputs.Add({ TEXT("Roughness"), CMOT_Float1 });
		Surface->RebuildOutputs();
		UMaterialEditingLibrary::ConnectMaterialProperty(Surface, TEXT(""), MP_BaseColor);
		UMaterialEditingLibrary::ConnectMaterialProperty(Surface, TEXT("Normal"), MP_Normal);
		UMaterialEditingLibrary::ConnectMaterialProperty(Surface, TEXT("Roughness"), MP_Roughness);
		auto* Specular = Expr<UMaterialExpressionConstant>(M, -350, 400);
		Specular->R = 0.3f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Specular, TEXT(""), MP_Specular);

		// What grows and lies on the ground.
		auto* LandUV = Expr<UMaterialExpressionLandscapeLayerCoords>(M, -900, 900);
		LandUV->MappingScale = float(Heights.Size - 1);
		auto* HeightMap = Texture(TEXT("Heights"), Heights.Texture, SAMPLERTYPE_LinearGrayscale, 1000);
		auto* Density = Custom(M, -350, 700, Framed(FString(GroundShaderCommon) + ScatterShader), CMOT_Float2,
			{ TEXT("LandUV"), TEXT("Heights"), TEXT("Paint0"), TEXT("Paint1") });
		UMaterialExpression* const DensityInputs[] = { LandUV, HeightMap, PaintA, PaintB };
		for (int32 i = 0; i < UE_ARRAY_COUNT(DensityInputs); ++i)
		{
			Density->Inputs[i].Input.Connect(0, DensityInputs[i]);
		}
		auto* Grass = Expr<UMaterialExpressionLandscapeGrassOutput>(M, 100, 700);
		Grass->GrassTypes.Reset();
		ULandscapeGrassType* const Types[] = { Scatter.Tufts, Scatter.Stones };
		for (int32 i = 0; i < UE_ARRAY_COUNT(Types); ++i)
		{
			auto* Mask = Expr<UMaterialExpressionComponentMask>(M, -100, 700 + i * 100);
			Mask->R = i == 0;
			Mask->G = i == 1;
			Mask->B = Mask->A = false;
			Mask->Input.Connect(0, Density);
			FGrassInput& In = Grass->GrassTypes.Add_GetRef(FGrassInput(Types[i]->GetFName()));
			In.GrassType = Types[i];
			In.Input.Connect(0, Mask);
		}
		UMaterialEditingLibrary::RecompileMaterial(M);
		Save(M);
		return M;
	}

	/**
	 * The sea surface: a spectrum of wind waves and ripples, each faded out as it gets
	 * too fine for its pixel and handed on to the roughness instead, and foam where
	 * the water runs up the shore.
	 */
	const TCHAR* WaterShader = TEXT(R"(
struct FBW1Sea
{
	float Hash(float2 P)
	{
		float3 Q = frac(P.xyx * 0.1031);
		Q += dot(Q, Q.yzx + 33.33);
		return frac((Q.x + Q.y) * Q.z);
	}
	float Noise(float2 P)
	{
		float2 I = floor(P), F = P - I;
		F = F * F * (3 - 2 * F);
		return lerp(lerp(Hash(I), Hash(I + float2(1, 0)), F.x), lerp(Hash(I + float2(0, 1)), Hash(I + float2(1, 1)), F.x), F.y);
	}
};
FBW1Sea S;
// Metres from here on, kept small for precision.
float2 P = (WorldPos.xy - 250000) * 0.01;
float2 Footprint = fwidth(P);
float Pixel = max(max(Footprint.x, Footprint.y), 1e-4);

// How deep the water is under this point, near enough: what the eye sees through
// it, tilted upright.
float Depth = max(SceneDepth - PixelDepth, 0) * abs(ToCamera.z);
float Open = smoothstep(10, 600, Depth);

// Wind comes in gusts that drift over the sea, roughening it in patches and leaving
// it glassy between them.
float2 Drift = P * 0.0035 + T * float2(0.004, 0.0025);
float Gust = smoothstep(0.25, 0.8, 0.65 * S.Noise(Drift * 4) + 0.35 * S.Noise(Drift * 13 + 3.1));
// Bend the wave fronts a little so no two crests run quite parallel.
float2 Q = P + (float2(S.Noise(P * 0.021 + 1.7), S.Noise(P * 0.021 + 5.3)) - 0.5) * 9;

const int Count = 36;
const float Wind = 0.6;
float2 Grad = 0;
float Lost = 0;
for (int i = 0; i < Count; i++)
{
	float Rank = i / float(Count - 1);
	float H1 = frac(sin(i * 12.9898 + 1.3) * 43758.5453);
	float H2 = frac(sin(i * 78.233 + 4.1) * 23421.631);
	float H3 = frac(sin(i * 39.425 + 7.7) * 17431.117);
	// From 80 m swell down to 4 cm ripples.
	float Len = 80 * pow(0.81, i) * lerp(0.88, 1.14, H1);
	// Long waves follow the wind; short ones go every which way.
	float A = Wind + (H2 - 0.5) * lerp(0.9, 3.4, Rank);
	float2 D = float2(cos(A), sin(A));
	float Speed = sqrt(9.81 * Len / 6.2831853);
	float Slope = lerp(0.03, 0.06, Rank);
	// Ripples come and go with the gusts; the swell dies in the shallows.
	Slope *= lerp(1, lerp(0.15, 1.35, Gust), smoothstep(12, 1, Len));
	Slope *= lerp(lerp(0.15, 1, Open), 1, smoothstep(3, 0.5, Len));
	// Too fine for its pixel: it can no longer be seen, only felt as roughness.
	float Seen = smoothstep(2, 6, Len / Pixel);
	float Phase = frac((dot(Q, D) - Speed * T) / Len + H3) * 6.2831853;
	Grad += D * (Slope * Seen * cos(Phase));
	Lost += 0.5 * Slope * Slope * (1 - Seen * Seen);
}

// Foam where the water runs up the beach.
float Swash = 0.5 + 0.5 * sin(T * 0.7 + S.Noise(P * 0.09) * 14);
float Broken = (S.Noise(P * 0.9 + T * 0.03) - 0.5) * 10;
float Edge = 1 - smoothstep(0, lerp(8, 32, Swash), Depth + Broken);
float Lace = smoothstep(0.45, 0.85, 0.6 * S.Noise(P * 2.7 + T * 0.08) + 0.4 * S.Noise(P * 8.3 - T * 0.12));
Foam = 0.8 * saturate(Edge * lerp(0.3, 1, Lace)) * smoothstep(1, 0.2, Pixel);

// GGX alpha: a calm sea's, widened by the slopes of the waves too fine to draw.
float Alpha = sqrt(0.0025 * 0.0025 + Lost);
Roughness = lerp(min(sqrt(Alpha), 0.28), 0.55, Foam);
Grad *= 1 - Foam;
return normalize(float3(-Grad, 1));
)");

	/** Single-layer water: wind waves, depth and shore foam. */
	UMaterial* MakeWaterMaterial()
	{
		UMaterial* M = NewAsset<UMaterial>(FString(Root) / TEXT("Materials"), TEXT("M_Water"));
		M->SetShadingModel(MSM_SingleLayerWater);
		M->BlendMode = BLEND_Opaque;

		auto* WP = Expr<UMaterialExpressionWorldPosition>(M, -800, 0);
		auto* Time = Expr<UMaterialExpressionTime>(M, -800, 100);
		auto* SceneDepth = Expr<UMaterialExpressionSceneDepthWithoutWater>(M, -800, 200);
		auto* PixelDepth = Expr<UMaterialExpressionPixelDepth>(M, -800, 300);
		auto* ToCamera = Expr<UMaterialExpressionCameraVectorWS>(M, -800, 400);
		auto* Sea = Custom(M, -400, 100, WaterShader, CMOT_Float3,
			{ TEXT("WorldPos"), TEXT("T"), TEXT("SceneDepth"), TEXT("PixelDepth"), TEXT("ToCamera") });
		UMaterialExpression* const Inputs[] = { WP, Time, SceneDepth, PixelDepth, ToCamera };
		for (int32 i = 0; i < UE_ARRAY_COUNT(Inputs); ++i)
		{
			Sea->Inputs[i].Input.Connect(0, Inputs[i]);
		}
		Sea->AdditionalOutputs.Add({ TEXT("Roughness"), CMOT_Float1 });
		Sea->AdditionalOutputs.Add({ TEXT("Foam"), CMOT_Float1 });
		Sea->RebuildOutputs();
		UMaterialEditingLibrary::ConnectMaterialProperty(Sea, TEXT(""), MP_Normal);
		UMaterialEditingLibrary::ConnectMaterialProperty(Sea, TEXT("Roughness"), MP_Roughness);

		// Opacity is how much of the surface covers the water itself: foam does, and
		// clear water lets the sea floor and the depths show.
		auto* Color = Expr<UMaterialExpressionConstant3Vector>(M, -400, -200);
		Color->Constant = FLinearColor(0.8f, 0.82f, 0.8f);
		UMaterialEditingLibrary::ConnectMaterialProperty(Color, TEXT(""), MP_BaseColor);
		UMaterialEditingLibrary::ConnectMaterialProperty(Sea, TEXT("Foam"), MP_Opacity);

		auto* Out = Expr<UMaterialExpressionSingleLayerWaterMaterialOutput>(M, 0, 300);
		auto* Scatter = Expr<UMaterialExpressionConstant3Vector>(M, -400, 400);
		// Per centimetre: clear enough in the shallows for the beach to fade into the
		// sea, and opaque a few metres down.
		Scatter->Constant = FLinearColor(0.0003f, 0.0015f, 0.0018f);
		auto* Absorb = Expr<UMaterialExpressionConstant3Vector>(M, -400, 550);
		Absorb->Constant = FLinearColor(0.016f, 0.0040f, 0.0028f);
		Out->ScatteringCoefficients.Connect(0, Scatter);
		Out->AbsorptionCoefficients.Connect(0, Absorb);
		UMaterialEditingLibrary::RecompileMaterial(M);
		Save(M);
		return M;
	}

	/** What the night adds to the sky: the moon in its phase, and stars. */
	const TCHAR* NightShader = TEXT(R"(
struct FBW1Night
{
	float Hash(float3 P)
	{
		P = frac(P * 0.3183099 + 0.1) * 17.0;
		return frac(P.x * P.y * P.z * (P.x + P.y + P.z));
	}
	float Noise(float2 P)
	{
		float2 I = floor(P), F = P - I;
		F = F * F * (3 - 2 * F);
		return lerp(lerp(Hash(float3(I, 7)), Hash(float3(I + float2(1, 0), 7)), F.x),
			lerp(Hash(float3(I + float2(0, 1), 7)), Hash(float3(I + float2(1, 1), 7)), F.x), F.y);
	}
};
FBW1Night S;
float3 V = -normalize(ToCamera);
float3 Out = 0;

// The moon is a ball lit from one side: how far round says how much of it shows lit.
// It is drawn several times its real size, as the game's is.
float3 M = normalize(MoonDirection);
float3 Right = normalize(cross(float3(0, 0, 1), M));
float3 Up = cross(M, Right);
float2 Q = float2(dot(V, Right), dot(V, Up)) / sin(radians(1.7));
float R2 = dot(Q, Q);
float Facing = step(0, dot(V, M));
float Disc = Facing * (1 - smoothstep(0.94, 1.0, R2));
float3 N = float3(Q, sqrt(saturate(1 - R2)));
float Phase = acos(clamp(2 * MoonLit - 1, -1, 1));
float Lit = smoothstep(-0.04, 0.22, dot(N, float3(sin(Phase), 0, cos(Phase))));
float Seas = 0.6 * S.Noise(Q * 2.2 + 3.1) + 0.4 * S.Noise(Q * 5.3 + 8.7);
float3 Face = lerp(float3(0.50, 0.55, 0.66), float3(1.0, 0.97, 0.90), smoothstep(0.35, 0.65, Seas));
Out += MoonGlow * Disc * (0.02 + Lit) * Face * 1.1 * (0.55 + 0.45 * N.z);
Out += MoonGlow * Facing * float3(0.45, 0.6, 1) * (0.12 * pow(saturate(dot(V, M)), 3000) + 0.02 * pow(saturate(dot(V, M)), 200)) * (0.3 + 0.7 * MoonLit);

// Stars: at most one to each cell of a grid the sky cuts through, most of them faint.
float3 P = V * 170;
float3 Cell = floor(P);
float H = S.Hash(Cell);
float3 At = 0.5 + 0.6 * (float3(S.Hash(Cell + 11.3), S.Hash(Cell + 23.7), S.Hash(Cell + 37.1)) - 0.5);
float Star = pow(H, 22) * smoothstep(0.13, 0.02, length(P - Cell - At));
float Twinkle = 0.75 + 0.25 * sin(T * (1.5 + 5 * S.Hash(Cell + 5.1)) + 40 * H);
float3 Tint = lerp(float3(1, 0.82, 0.66), float3(0.72, 0.84, 1), S.Hash(Cell + 3.3));
// They fade into the thicker air near the horizon, and the moon hides those behind it.
Out += Stars * Star * Twinkle * Tint * 14 * smoothstep(0.0, 0.25, V.z) * (1 - Disc);
return Out;
)");

	/**
	 * The sky dome's material. A scene with one leaves the sky to it, so it shows the
	 * air's own light and the sun's disc as the engine works them out, and adds the
	 * night. ABW1Sky sets the parameters from the time of day.
	 */
	UMaterial* MakeSkyMaterial()
	{
		UMaterial* M = NewAsset<UMaterial>(FString(Root) / TEXT("Materials"), TEXT("M_Sky"));
		M->SetShadingModel(MSM_Unlit);
		M->BlendMode = BLEND_Opaque;
		M->TwoSided = true;
		M->bIsSky = true;

		auto* Air = Expr<UMaterialExpressionSkyAtmosphereViewLuminance>(M, -700, -300);
		auto* SunDisc = Expr<UMaterialExpressionSkyAtmosphereLightDiskLuminance>(M, -700, -150);
		SunDisc->LightIndex = 0;

		auto* ToCamera = Expr<UMaterialExpressionCameraVectorWS>(M, -1100, 50);
		auto* MoonDirection = Expr<UMaterialExpressionVectorParameter>(M, -1100, 200);
		MoonDirection->ParameterName = TEXT("MoonDirection");
		MoonDirection->DefaultValue = FLinearColor(0.f, 0.f, -1.f);
		auto Scalar = [M](const TCHAR* Name, int32 Y)
		{
			auto* P = Expr<UMaterialExpressionScalarParameter>(M, -1100, Y);
			P->ParameterName = Name;
			P->DefaultValue = 0.f;
			return P;
		};
		auto* Time = Expr<UMaterialExpressionTime>(M, -1100, 800);
		auto* Night = Custom(M, -700, 100, NightShader, CMOT_Float3,
			{ TEXT("ToCamera"), TEXT("MoonDirection"), TEXT("MoonLit"), TEXT("MoonGlow"), TEXT("Stars"), TEXT("T") });
		UMaterialExpression* const NightInputs[] = { ToCamera, MoonDirection, Scalar(TEXT("MoonLit"), 350), Scalar(TEXT("MoonGlow"), 500), Scalar(TEXT("Stars"), 650), Time };
		for (int32 i = 0; i < UE_ARRAY_COUNT(NightInputs); ++i)
		{
			Night->Inputs[i].Input.Connect(0, NightInputs[i]);
		}

		auto* Day = Expr<UMaterialExpressionAdd>(M, -400, -250);
		Day->A.Connect(0, Air);
		Day->B.Connect(0, SunDisc);
		auto* All = Expr<UMaterialExpressionAdd>(M, -200, -100);
		All->A.Connect(0, Day);
		All->B.Connect(0, Night);
		UMaterialEditingLibrary::ConnectMaterialProperty(All, TEXT(""), MP_EmissiveColor);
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
	/**
	 * The player's hand (see ABW1World::ApplyHand), with its mesh's BaseTexture. It
	 * is skin: light goes a little way in and comes out redder, which the game's
	 * object materials, made for leaves, would let all the way through.
	 */
	void MakeHandMaterial()
	{
		UMaterial* M = NewAsset<UMaterial>(FString(Root) / TEXT("Materials"), TEXT("M_Hand"));
		M->BlendMode = BLEND_Opaque;
		M->SetShadingModel(MSM_Subsurface);
		auto* Tex = Expr<UMaterialExpressionTextureSampleParameter2D>(M, -700, 0);
		Tex->ParameterName = TEXT("BaseTexture");
		Tex->Texture = LoadObject<UTexture2D>(nullptr, TEXT("/Engine/EngineResources/WhiteSquareTexture.WhiteSquareTexture"));
		UMaterialEditingLibrary::ConnectMaterialProperty(Tex, TEXT("RGB"), MP_BaseColor);
		auto* Blood = Expr<UMaterialExpressionConstant3Vector>(M, -700, 250);
		Blood->Constant = FLinearColor(1.f, 0.3f, 0.15f);
		auto* Under = Expr<UMaterialExpressionMultiply>(M, -350, 200);
		Under->A.Connect(0, Tex);
		Under->B.Connect(0, Blood);
		UMaterialEditingLibrary::ConnectMaterialProperty(Under, TEXT(""), MP_SubsurfaceColor);
		// How far the light goes in.
		auto* Depth = Expr<UMaterialExpressionConstant>(M, -350, 350);
		Depth->R = 0.4f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Depth, TEXT(""), MP_Opacity);
		auto* Rough = Expr<UMaterialExpressionConstant>(M, -350, 450);
		Rough->R = 0.55f;
		UMaterialEditingLibrary::ConnectMaterialProperty(Rough, TEXT(""), MP_Roughness);
		UMaterialEditingLibrary::RecompileMaterial(M);
		Save(M);
	}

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

	/**
	 * A box of smooth noise that repeats in every direction, for mist to be cut out
	 * of: billows in red, the wisps at their edges in green.
	 */
	UVolumeTexture* MakeMistNoise()
	{
		constexpr int32 N = 64;
		auto Lattice = [](int32 X, int32 Y, int32 Z, int32 Period, uint32 Seed)
		{
			const auto Wrap = [Period](int32 V) { return uint32(((V % Period) + Period) % Period); };
			uint32 H = Wrap(X) * 374761393u + Wrap(Y) * 668265263u + Wrap(Z) * 2246822519u + Seed * 3266489917u;
			H = (H ^ (H >> 13)) * 1274126177u;
			return float((H ^ (H >> 16)) & 0xffff) / 65535.f;
		};
		// Value noise with `Period` cells to the box.
		auto Value = [&Lattice](const FVector3f& At, int32 Period, uint32 Seed)
		{
			const FVector3f P = At * float(Period);
			const FIntVector I(FMath::FloorToInt32(P.X), FMath::FloorToInt32(P.Y), FMath::FloorToInt32(P.Z));
			FVector3f F(P.X - I.X, P.Y - I.Y, P.Z - I.Z);
			F = F * F * (FVector3f(3.f) - 2.f * F);
			float Corners[2][2][2];
			for (int32 k = 0; k < 8; ++k)
			{
				Corners[k & 1][(k >> 1) & 1][k >> 2] = Lattice(I.X + (k & 1), I.Y + ((k >> 1) & 1), I.Z + (k >> 2), Period, Seed);
			}
			const auto Along = [&](int32 Y, int32 Z) { return FMath::Lerp(Corners[0][Y][Z], Corners[1][Y][Z], F.X); };
			return FMath::Lerp(FMath::Lerp(Along(0, 0), Along(1, 0), F.Y), FMath::Lerp(Along(0, 1), Along(1, 1), F.Y), F.Z);
		};
		// Sums of noise bunch up around a half: spread them over the whole range.
		const auto Spread = [](float V, float By) { return uint8(FMath::Clamp((V - 0.5f) * By + 0.5f, 0.f, 1.f) * 255.f); };
		TArray<uint8> Bgra;
		Bgra.SetNumUninitialized(N * N * N * 4);
		uint8* Out = Bgra.GetData();
		for (int32 Z = 0; Z < N; ++Z)
		{
			for (int32 Y = 0; Y < N; ++Y)
			{
				for (int32 X = 0; X < N; ++X, Out += 4)
				{
					const FVector3f P((X + 0.5f) / N, (Y + 0.5f) / N, (Z + 0.5f) / N);
					const float Billow = 0.5f * Value(P, 4, 1) + 0.3f * Value(P, 8, 2) + 0.2f * Value(P, 16, 3);
					const float Wisp = 0.55f * Value(P, 8, 4) + 0.3f * Value(P, 16, 5) + 0.15f * Value(P, 32, 6);
					Out[0] = 0;
					Out[1] = Spread(Wisp, 2.6f);
					Out[2] = Spread(Billow, 2.4f);
					Out[3] = 255;
				}
			}
		}
		UVolumeTexture* Tex = NewAsset<UVolumeTexture>(FString(Root) / TEXT("Textures"), TEXT("T_MistNoise"));
		Tex->Source.Init(N, N, N, 1, TSF_BGRA8, Bgra.GetData());
		Tex->SRGB = false;
		Tex->CompressionSettings = TC_VectorDisplacementmap;
		Tex->MipGenSettings = TMGS_NoMipmaps;
		Tex->NeverStream = true;
		Tex->AddressMode = TA_Wrap;
		Tex->PostEditChange();
		Save(Tex);
		return Tex;
	}

	/**
	 * Mist, worked out along the line of sight through a ball of it: a layer that lies
	 * on the ground and thins out upwards and towards the ball's edge, with drifting
	 * billows cut out of it. It is lit by the sun and the moon as the air leaves them,
	 * in the shadow of the land, and by the sky.
	 */
	const TCHAR* MistShader = TEXT(R"(
struct FBW1Mist
{
	Texture2D HeightTex;
	SamplerState HeightSmp;
	Texture3D NoiseTex;
	SamplerState NoiseSmp;
	float3 C;
	float R;
	float Tall;
	float T;

	float Ground(float2 P)
	{
		float2 UV = ((P - float2(ORIGIN)) / SPACING + 0.5) / SIZE;
		return max(Texture2DSampleLevel(HeightTex, HeightSmp, UV, 0).r, SEA);
	}
	// How much mist there is at P, H above the ground: 0 to 1.
	float Amount(float3 P, float H, bool bWisps)
	{
		float Edge = 1 - smoothstep(0.6, 1.0, length(P - C) / R);
		if (Edge <= 0 || H < -60 || H > 1.4 * Tall)
		{
			return 0;
		}
		// Mist lies in layers: its shapes are flatter than they are wide.
		float3 Q = P * float3(1, 1, 2.4);
		float Billow = Texture3DSampleLevel(NoiseTex, NoiseSmp, Q / 4600.0 + float3(0.012, 0.007, -0.004) * T, 0).r;
		// It stands taller in some places than in others.
		float Top = Tall * (0.95 + 0.45 * sin(P.x / 2300.0 + 0.05 * T) * sin(P.y / 3100.0 + 1.7 - 0.03 * T));
		float Layer = smoothstep(-60, 140, H) * (1 - smoothstep(0.15 * Top, Top, H));
		float A = saturate((Edge * Layer * 1.5 - (1 - Billow) * 0.9) / 0.7);
		if (bWisps && A > 0)
		{
			float Wisp = Texture3DSampleLevel(NoiseTex, NoiseSmp, Q / 1700.0 + float3(-0.021, 0.026, 0.013) * T, 0).g;
			A = saturate(A - (1 - Wisp) * 0.45 * (1 - 0.55 * A));
		}
		return A;
	}
	// How much of a light in direction L reaches P past the land.
	// Looked for at a few distances, spread differently for each pixel and frame.
	float Reached(float3 P, float3 L, float Spread)
	{
		float Hidden = 0;
		float D = 900 * (1 + Spread);
		for (int k = 0; k < 8; k++)
		{
			Hidden = max(Hidden, smoothstep(-0.06 * D, 0.06 * D, Ground(P.xy + L.xy * D) - (P.z + L.z * D)));
			D *= 2;
		}
		return 1 - Hidden;
	}
	// Light scattered mostly onwards, some of it every way.
	float Phase(float Cos)
	{
		float G = 0.7;
		float Onward = (1 - G * G) / (12.566 * pow(1 + G * G - 2 * G * Cos, 1.5));
		return 0.15 + 0.4 * Onward;
	}
};
FBW1Mist S;
S.HeightTex = Heights;
S.HeightSmp = HeightsSampler;
S.NoiseTex = Noise;
S.NoiseSmp = NoiseSampler;
S.C = Centre;
S.R = Radius;
S.Tall = Tall;
S.T = T;

float3 Ray = WorldPos - Eye;
float Reach = length(Ray);
Ray /= Reach;
// Where the line of sight is inside the ball, and in front of what is behind it.
float3 From = Eye - Centre;
float B = dot(From, Ray);
float Inside = B * B - dot(From, From) + Radius * Radius;
if (Inside <= 0)
{
	return 0;
}
float T0 = max(-B - sqrt(Inside), 0);
float T1 = min(-B + sqrt(Inside), Reach * SceneDepth / max(PixelDepth, 1));
if (T1 <= T0)
{
	return 0;
}

float3 SunTo = normalize(SunDirection);
float3 MoonTo = normalize(MoonDirection);
float SunPhase = S.Phase(dot(Ray, SunTo));
float MoonPhase = S.Phase(dot(Ray, MoonTo));
// The sky's light from above, as the engine holds it for whatever the sky lights.
float4 Up = float4(0, 0, 1, 1);
float3 Sky = max(0, float3(dot(View.SkyIrradianceEnvironmentMap[0], Up), dot(View.SkyIrradianceEnvironmentMap[1], Up), dot(View.SkyIrradianceEnvironmentMap[2], Up)))
	* View.SkyLightColor.rgb;

const int Steps = 12;
float Dt = (T1 - T0) / Steps;
// Each pixel starts a little further along, differently each frame, so the steps
// do not show as bands once the frames are blended.
float Start = InterleavedGradientNoise(Parameters.SvPosition.xy, View.StateFrameIndexMod8);
float Through = 1;
float3 Light = 0;
float SunReached = 1;
// The land's shadow is looked for where the line of sight meets the mist, and once
// more when half of what is behind is hidden: a patch is thin, so that is enough.
int Looked = dot(SunLight, 1) > 0.0001 ? 0 : 2;
for (int i = 0; i < Steps; i++)
{
	float3 P = Eye + Ray * (T0 + (i + Start) * Dt);
	float H = P.z - S.Ground(P.xy);
	float A = S.Amount(P, H, true);
	if (A <= 0)
	{
		continue;
	}
	if (Looked == 0 || (Looked == 1 && Through < 0.55))
	{
		// Mist in the shade still has some of the sun, from the lit mist and land by it.
		SunReached = lerp(0.06, 1, S.Reached(P, SunTo, frac(Start + 0.37 * i)));
		Looked++;
	}
	// Mist between here and the light dims it: less so than it would a single ray,
	// since light finds its way round.
	float Above = min(max(Tall - H, 0) / max(SunTo.z, 0.2), Radius);
	float Dimmed = Density * Above * 0.5 * (A + S.Amount(P + SunTo * 0.25 * Above, H + SunTo.z * 0.25 * Above, false));
	float Own = max(exp(-Dimmed), 0.7 * exp(-0.25 * Dimmed));
	float3 Lit = SunLight * SunReached * Own * SunPhase + MoonLight * Own * MoonPhase + Sky * Ambient * (0.6 + 0.4 * saturate(H / Tall));
	float Kept = exp(-A * Density * Dt);
	Light += Through * (1 - Kept) * Lit;
	Through *= Kept;
	if (Through < 0.02)
	{
		break;
	}
}
return float4(Light * Tint, 1 - Through);
)");

	UMaterial* MakeMistMaterial(const FHeights& Heights, float SeaLevel)
	{
		UVolumeTexture* NoiseTexture = MakeMistNoise();
		UMaterial* M = NewAsset<UMaterial>(FString(Root) / TEXT("Materials"), TEXT("M_FxMist"));
		M->SetShadingModel(MSM_Unlit);
		// What the mist adds and how much it hides are worked out together.
		M->BlendMode = BLEND_AlphaComposite;
		// The mesh is only the ball the mist is in, and is drawn from its inside: its
		// far side must draw even where the land is nearer.
		M->bDisableDepthTest = true;
		M->TwoSided = false;

		auto Scalar = [M](const TCHAR* Name, float Default, int32 Y)
		{
			auto* P = Expr<UMaterialExpressionScalarParameter>(M, -1300, Y);
			P->ParameterName = Name;
			P->DefaultValue = Default;
			return P;
		};
		auto Vector = [M](const TCHAR* Name, const FLinearColor& Default, int32 Y)
		{
			auto* P = Expr<UMaterialExpressionVectorParameter>(M, -1300, Y);
			P->ParameterName = Name;
			P->DefaultValue = Default;
			return P;
		};
		auto* WorldPos = Expr<UMaterialExpressionWorldPosition>(M, -1300, -600);
		auto* Eye = Expr<UMaterialExpressionCameraPositionWS>(M, -1300, -500);
		auto* SceneDepth = Expr<UMaterialExpressionSceneDepth>(M, -1300, -400);
		auto* PixelDepth = Expr<UMaterialExpressionPixelDepth>(M, -1300, -300);
		auto* Time = Expr<UMaterialExpressionTime>(M, -1300, -200);
		auto* Map = Expr<UMaterialExpressionTextureObject>(M, -1300, -100);
		Map->Texture = Heights.Texture;
		Map->SamplerType = SAMPLERTYPE_LinearGrayscale;
		auto* Noise = Expr<UMaterialExpressionTextureObject>(M, -1300, 0);
		Noise->Texture = NoiseTexture;
		Noise->SamplerType = SAMPLERTYPE_LinearColor;
		auto* SunLight = Expr<UMaterialExpressionSkyAtmosphereLightIlluminance>(M, -1300, 900);
		SunLight->LightIndex = 0;
		SunLight->WorldPosition.Connect(0, WorldPos);
		auto* SunDirection = Expr<UMaterialExpressionSkyAtmosphereLightDirection>(M, -1300, 1000);
		SunDirection->LightIndex = 0;
		auto* MoonLight = Expr<UMaterialExpressionSkyAtmosphereLightIlluminance>(M, -1300, 1100);
		MoonLight->LightIndex = 1;
		MoonLight->WorldPosition.Connect(0, WorldPos);
		auto* MoonDirection = Expr<UMaterialExpressionSkyAtmosphereLightDirection>(M, -1300, 1200);
		MoonDirection->LightIndex = 1;

		FString Code = MistShader;
		Code.ReplaceInline(TEXT("ORIGIN"), *FString::Printf(TEXT("%f, %f"), Heights.Origin.X, Heights.Origin.Y), ESearchCase::CaseSensitive);
		Code.ReplaceInline(TEXT("SPACING"), *FString::Printf(TEXT("%f"), Heights.Spacing), ESearchCase::CaseSensitive);
		Code.ReplaceInline(TEXT("SIZE"), *FString::Printf(TEXT("%d.0"), Heights.Size), ESearchCase::CaseSensitive);
		Code.ReplaceInline(TEXT("SEA"), *FString::Printf(TEXT("%.2f"), SeaLevel), ESearchCase::CaseSensitive);
		auto* Mist = Custom(M, -700, 0, Code, CMOT_Float4,
			{ TEXT("WorldPos"), TEXT("Eye"), TEXT("SceneDepth"), TEXT("PixelDepth"), TEXT("T"), TEXT("Heights"), TEXT("Noise"),
				TEXT("Centre"), TEXT("Radius"), TEXT("Tall"), TEXT("Density"), TEXT("Tint"), TEXT("Ambient"),
				TEXT("SunLight"), TEXT("SunDirection"), TEXT("MoonLight"), TEXT("MoonDirection") });
		UMaterialExpression* const Inputs[] = { WorldPos, Eye, SceneDepth, PixelDepth, Time, Map, Noise,
			Vector(TEXT("Centre"), FLinearColor(0.f, 0.f, 0.f), 100), Scalar(TEXT("Radius"), 3000.f, 250), Scalar(TEXT("Tall"), 1200.f, 330),
			Scalar(TEXT("Density"), 0.0004f, 410), Vector(TEXT("Tint"), FLinearColor(1.f, 1.f, 1.f), 490), Scalar(TEXT("Ambient"), 0.7f, 640),
			SunLight, SunDirection, MoonLight, MoonDirection };
		for (int32 i = 0; i < UE_ARRAY_COUNT(Inputs); ++i)
		{
			Mist->Inputs[i].Input.Connect(0, Inputs[i]);
		}
		auto* Colour = Expr<UMaterialExpressionComponentMask>(M, -350, -50);
		Colour->R = Colour->G = Colour->B = true;
		Colour->A = false;
		Colour->Input.Connect(0, Mist);
		auto* Hidden = Expr<UMaterialExpressionComponentMask>(M, -350, 100);
		Hidden->R = Hidden->G = Hidden->B = false;
		Hidden->A = true;
		Hidden->Input.Connect(0, Mist);
		UMaterialEditingLibrary::ConnectMaterialProperty(Colour, TEXT(""), MP_EmissiveColor);
		UMaterialEditingLibrary::ConnectMaterialProperty(Hidden, TEXT(""), MP_Opacity);

		// Nothing translucent draws from under the water, so the part of the ball that
		// would be down there is flattened onto the surface. Only the outline matters:
		// the mist is worked out from the line of sight, not from the mesh.
		auto* Vertex = Expr<UMaterialExpressionWorldPosition>(M, -700, 500);
		Vertex->WorldPositionShaderOffset = WPT_ExcludeAllShaderOffsets;
		auto* Afloat = Custom(M, -350, 500,
			FString::Printf(TEXT("return float3(0, 0, max(%.2f - Vertex.z, 0));"), SeaLevel + 30.f), CMOT_Float3, { TEXT("Vertex") });
		Afloat->Inputs[0].Input.Connect(0, Vertex);
		UMaterialEditingLibrary::ConnectMaterialProperty(Afloat, TEXT(""), MP_WorldPositionOffset);
		UMaterialEditingLibrary::RecompileMaterial(M);
		Save(M);
		return M;
	}

	/** The trees, bushes and hedges among the game's meshes. */
	bool IsTree(const FString& MeshName)
	{
		static const TCHAR* const Kinds[] = { TEXT("T_COPSE"), TEXT("T_BEECH"), TEXT("T_BIRCH"), TEXT("T_BUSH"), TEXT("T_CEDAR"), TEXT("T_CONIFER"),
			TEXT("T_CYPRESS"), TEXT("T_HEDGE"), TEXT("T_OAK"), TEXT("T_OLIVE"), TEXT("T_PALM"), TEXT("T_PINE") };
		for (const TCHAR* Kind : Kinds)
		{
			if (MeshName.StartsWith(Kind))
			{
				return true;
			}
		}
		return false;
	}

	/**
	 * The trees whose crown is one rounded mass of leaves, which tufts can be put
	 * around. A conifer is not: its cards show tiers of branches, and tufts blur them.
	 */
	bool HasRoundCrown(const FString& MeshName)
	{
		static const TCHAR* const Kinds[] = { TEXT("T_BEECH"), TEXT("T_BIRCH"), TEXT("T_BUSH"), TEXT("T_OAK"), TEXT("T_OLIVE") };
		for (const TCHAR* Kind : Kinds)
		{
			if (MeshName.StartsWith(Kind))
			{
				return true;
			}
		}
		return false;
	}

	struct FTreeTriangle
	{
		FVector3f Position[3];
		FVector2f UV[3];
		int32 Material = 0;
	};

	/** A run of triangles of an exported mesh that share a material. */
	struct FMeshSection
	{
		uint32 Material = 0;
		TArray<float> Positions, Normals, UVs;
		TArray<uint32> Indices;

		uint32 NumVertices() const { return Positions.Num() / 3; }
		FVector3f Position(uint32 V) const { return FVector3f(Positions[V * 3], Positions[V * 3 + 1], Positions[V * 3 + 2]); }
		FVector2f UV(uint32 V) const { return FVector2f(UVs[V * 2], UVs[V * 2 + 1]); }
		/** Whether three indices name a triangle: the game's meshes hold some that do not. */
		bool IsTriangle(uint32 A, uint32 B, uint32 C) const
		{
			return A < NumVertices() && B < NumVertices() && C < NumVertices() && A != B && B != C && A != C;
		}
	};

	/** Read a mesh as `bw1 export-meshes` wrote it. */
	bool LoadMeshSections(const FString& File, TArray<FMeshSection>& Sections)
	{
		TArray<uint8> Data;
		if (!FFileHelper::LoadFileToArray(Data, *File) || Data.Num() < 8 || FMemory::Memcmp(Data.GetData(), "BWM1", 4) != 0)
		{
			UE_LOG(LogBW1Import, Error, TEXT("Bad mesh file %s"), *File);
			return false;
		}
		int64 Off = 4;
		auto Read = [&](void* Out, int64 Bytes)
		{
			if (Off + Bytes > Data.Num())
			{
				return false;
			}
			FMemory::Memcpy(Out, Data.GetData() + Off, Bytes);
			Off += Bytes;
			return true;
		};
		uint32 SectionCount = 0;
		Read(&SectionCount, 4);
		for (uint32 S = 0; S < SectionCount; ++S)
		{
			FMeshSection& Section = Sections.AddDefaulted_GetRef();
			uint32 NumV = 0, NumI = 0;
			if (!Read(&Section.Material, 4) || !Read(&NumV, 4) || !Read(&NumI, 4) || 32 * int64(NumV) + 4 * int64(NumI) > Data.Num() - Off)
			{
				UE_LOG(LogBW1Import, Error, TEXT("Mesh file %s is cut short"), *File);
				return false;
			}
			Section.Positions.SetNumUninitialized(NumV * 3);
			Section.Normals.SetNumUninitialized(NumV * 3);
			Section.UVs.SetNumUninitialized(NumV * 2);
			Section.Indices.SetNumUninitialized(NumI);
			Read(Section.Positions.GetData(), 12 * int64(NumV));
			Read(Section.Normals.GetData(), 12 * int64(NumV));
			Read(Section.UVs.GetData(), 8 * int64(NumV));
			Read(Section.Indices.GetData(), 4 * int64(NumI));
		}
		return true;
	}

	/** A mesh's triangles one by one, for measuring it. */
	TArray<FTreeTriangle> TrianglesOf(const TArray<FMeshSection>& Sections)
	{
		TArray<FTreeTriangle> Triangles;
		for (const FMeshSection& Section : Sections)
		{
			for (int32 K = 0; K + 2 < Section.Indices.Num(); K += 3)
			{
				const uint32 Corners[3] = { Section.Indices[K], Section.Indices[K + 1], Section.Indices[K + 2] };
				if (!Section.IsTriangle(Corners[0], Corners[1], Corners[2]))
				{
					continue;
				}
				FTreeTriangle& Triangle = Triangles.AddDefaulted_GetRef();
				Triangle.Material = int32(Section.Material);
				for (int32 Corner = 0; Corner < 3; ++Corner)
				{
					Triangle.Position[Corner] = Section.Position(Corners[Corner]);
					Triangle.UV[Corner] = Section.UV(Corners[Corner]);
				}
			}
		}
		return Triangles;
	}

	/** A decoded image, for looking up what a card shows. */
	struct FPixels
	{
		TArray<uint8> Bgra;
		int32 Width = 0, Height = 0;

		float Alpha(FVector2f UV) const
		{
			if (Width <= 0 || Height <= 0)
			{
				return 1.f;
			}
			const int32 X = FMath::Clamp(int32(FMath::Frac(UV.X) * Width), 0, Width - 1);
			const int32 Y = FMath::Clamp(int32(FMath::Frac(UV.Y) * Height), 0, Height - 1);
			return Bgra[(Y * Width + X) * 4 + 3] / 255.f;
		}
	};

	/**
	 * Find a tree's crown from what its cards show: the texels that are drawn, placed
	 * where their card puts them. The crown starts where the tree first widens.
	 */
	FTreeShape MeasureTree(const TArray<FTreeTriangle>& Triangles, TFunctionRef<float(int32, FVector2f)> Alpha)
	{
		TArray<FVector3f> Leaves;
		const int32 Steps = 24;
		for (const FTreeTriangle& T : Triangles)
		{
			for (int32 i = 0; i < Steps; ++i)
			{
				for (int32 j = 0; i + j < Steps; ++j)
				{
					const float A = (i + 0.33f) / Steps, B = (j + 0.33f) / Steps, C = 1.f - A - B;
					if (Alpha(T.Material, T.UV[0] * A + T.UV[1] * B + T.UV[2] * C) >= CutOutAt)
					{
						Leaves.Add(T.Position[0] * A + T.Position[1] * B + T.Position[2] * C);
					}
				}
			}
		}
		FTreeShape Shape;
		if (Leaves.IsEmpty())
		{
			return Shape;
		}
		float Top = 0.f;
		for (const FVector3f& P : Leaves)
		{
			Top = FMath::Max(Top, P.Z);
		}
		const int32 Bins = 24;
		float Reach[Bins] = {};
		float Widest = 0.f;
		for (const FVector3f& P : Leaves)
		{
			float& R = Reach[FMath::Clamp(int32(P.Z / FMath::Max(Top, 1.f) * Bins), 0, Bins - 1)];
			R = FMath::Max(R, FVector2f(P.X, P.Y).Size());
			Widest = FMath::Max(Widest, R);
		}
		int32 First = 0;
		while (First < Bins - 1 && Reach[First] < 0.4f * Widest)
		{
			++First;
		}
		const float Under = Top * First / Bins;
		FBox3f Crown(ForceInit);
		FVector3f Middle[Bins] = {};
		int32 Count[Bins] = {};
		for (const FVector3f& P : Leaves)
		{
			if (P.Z >= Under)
			{
				Crown += P;
			}
			const int32 Bin = FMath::Clamp(int32(P.Z / FMath::Max(Top, 1.f) * Bins), 0, Bins - 1);
			Middle[Bin] += P;
			++Count[Bin];
		}
		// A leaning tree's crown is not over its foot, so each slice has its own middle.
		float Out[Bins] = {};
		for (const FVector3f& P : Leaves)
		{
			const int32 Bin = FMath::Clamp(int32(P.Z / FMath::Max(Top, 1.f) * Bins), 0, Bins - 1);
			Out[Bin] = FMath::Max(Out[Bin], FVector2f(P.X - Middle[Bin].X / Count[Bin], P.Y - Middle[Bin].Y / Count[Bin]).Size());
		}
		for (int32 Bin = First; Bin < Bins; ++Bin)
		{
			if (Count[Bin] > 0)
			{
				Shape.Slices.Add(FVector4f(Middle[Bin].X / Count[Bin], Middle[Bin].Y / Count[Bin], Top * (Bin + 0.5f) / Bins, Out[Bin]));
			}
		}
		Shape.Centre = Crown.GetCenter();
		Shape.Size = Crown.GetExtent().ComponentMax(FVector3f(1.f));
		// A bush is all crown, but a shadow cast from the ground would sink into a slope.
		Shape.Skirt = FMath::Max(Under, 0.2f * Top);
		return Shape;
	}

	/** A tuft of leaves that turns to face whoever looks at it. */
	struct FLeafTuft
	{
		FVector3f At;
		/** Half its width. */
		float Size;
		/** How far it is turned about the line of sight, and how bright it is. */
		float Turn;
		float Shade;
	};

	/**
	 * A crown drawn as a few cards is as flat as they are. Tufts of leaves around
	 * it, each facing the camera, give it a surface that is in front of the cards
	 * from wherever it is seen: more of them where the crown is wide, none at its
	 * underside, which is the trunk's.
	 */
	TArray<FLeafTuft> PlaceLeafTufts(const FTreeShape& Shape, int32 Seed)
	{
		TArray<FLeafTuft> Tufts;
		float Widest = 0.f, Girth = 0.f;
		for (const FVector4f& Slice : Shape.Slices)
		{
			Widest = FMath::Max(Widest, Slice.W);
			Girth += Slice.W;
		}
		if (Shape.Slices.Num() < 3 || Widest <= 0.f)
		{
			return Tufts;
		}
		FRandomStream Random(Seed);
		const int32 Count = FMath::Clamp(FMath::RoundToInt32(10.f + Widest / 40.f), 10, 22);
		for (int32 i = 0; i < Count; ++i)
		{
			// The same share of the crown's girth lies between one tuft and the next.
			float Along = Girth * (i + Random.FRandRange(0.2f, 0.8f)) / Count;
			int32 At = 0;
			while (At < Shape.Slices.Num() - 1 && Along > Shape.Slices[At].W)
			{
				Along -= Shape.Slices[At++].W;
			}
			const FVector4f& Slice = Shape.Slices[At];
			// Each a golden angle on from the last, which never lines them up.
			const float Angle = i * 2.39996f + Random.FRandRange(-0.3f, 0.3f);
			const float Reach = FMath::Max(Slice.W, 0.3f * Widest);
			FLeafTuft& Tuft = Tufts.AddDefaulted_GetRef();
			Tuft.Size = 0.4f * Reach * Random.FRandRange(0.85f, 1.15f);
			// Its far edge is where the crown ends, and its lower edge not far under the crown.
			const float Out = FMath::Max(Slice.W - Tuft.Size, 0.f);
			const float Height = FMath::Max(Slice.Z + Random.FRandRange(-0.2f, 0.2f) * Tuft.Size, Shape.Slices[0].Z + 0.5f * Tuft.Size);
			Tuft.At = FVector3f(Slice.X + Out * FMath::Cos(Angle), Slice.Y + Out * FMath::Sin(Angle), Height);
			Tuft.Turn = Random.FRandRange(0.f, UE_TWO_PI);
			Tuft.Shade = Random.FRandRange(0.82f, 1.08f);
		}
		return Tufts;
	}

	/** How tall the game's broadleaf trees are, which a forest is planted with. */
	const float ForestTreeHeight = 1270.f;

	/**
	 * The game draws a forest as a few sheets of canopy, one over the other, laid
	 * over the ground. Seen as more than a distant smudge they are sheets. So trees
	 * are planted under them instead: one for every few paces, as tall as the
	 * canopy is there, which makes them small at the forest's edge.
	 */
	FBW1Forest PlantForest(const TArray<FTreeTriangle>& Canopy, TConstArrayView<int32> Kinds, int32 Seed)
	{
		FBW1Forest Forest;
		FBox2f Bounds(ForceInit);
		for (const FTreeTriangle& T : Canopy)
		{
			for (const FVector3f& P : T.Position)
			{
				Bounds += FVector2f(P.X, P.Y);
			}
		}
		// How high the canopy is over a point of the ground: nothing outside the forest.
		auto Height = [&Canopy](FVector2f At)
		{
			float Highest = 0.f;
			for (const FTreeTriangle& T : Canopy)
			{
				const FVector2f A(T.Position[0].X, T.Position[0].Y), B(T.Position[1].X, T.Position[1].Y), C(T.Position[2].X, T.Position[2].Y);
				const float Area = (B - A) ^ (C - A);
				if (FMath::Abs(Area) < 1.f)
				{
					continue;
				}
				const float U = ((B - At) ^ (C - At)) / Area, V = ((C - At) ^ (A - At)) / Area, W = 1.f - U - V;
				if (U >= 0.f && V >= 0.f && W >= 0.f)
				{
					Highest = FMath::Max(Highest, T.Position[0].Z * U + T.Position[1].Z * V + T.Position[2].Z * W);
				}
			}
			return Highest;
		};
		FRandomStream Random(Seed);
		const float Pace = 700.f;
		for (float Y = Bounds.Min.Y; Y < Bounds.Max.Y; Y += Pace)
		{
			for (float X = Bounds.Min.X; X < Bounds.Max.X; X += Pace)
			{
				const FVector2f At(X + Random.FRandRange(0.1f, 0.9f) * Pace, Y + Random.FRandRange(0.1f, 0.9f) * Pace);
				const float Tall = Height(At) * Random.FRandRange(0.85f, 1.15f);
				if (Tall < 0.3f * ForestTreeHeight)
				{
					continue;
				}
				FBW1ForestTree& Tree = Forest.Trees.AddDefaulted_GetRef();
				Tree.Mesh = Kinds[Random.RandHelper(Kinds.Num())];
				Tree.At = At;
				Tree.Turn = Random.FRandRange(0.f, 360.f);
				Tree.Scale = FMath::Min(Tall / ForestTreeHeight, 1.3f);
			}
		}
		return Forest;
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
		UMaterial* Tree = nullptr;
		TMap<FString, TSharedPtr<FPixels>> Pixels;
		/** The textures that a masked material cuts its shape out of. */
		TSet<FString> CutOutTextures;

		/** A mesh texture's pixels, to see what a card shows. */
		const FPixels& MeshPixels(const FString& File)
		{
			TSharedPtr<FPixels>& Found = Pixels.FindOrAdd(File);
			if (!Found)
			{
				Found = MakeShared<FPixels>();
				if (!File.IsEmpty())
				{
					LoadImage(MeshTextureFile(File), Found->Bgra, Found->Width, Found->Height);
				}
			}
			return *Found;
		}

		/** Where a mesh texture is read from: a sharper one in `hd` takes the place of the game's. */
		FString MeshTextureFile(const FString& File) const
		{
			const FString Sharper = ExportDir / TEXT("meshes/hd") / File;
			return FPaths::FileExists(Sharper) ? Sharper : ExportDir / TEXT("meshes") / File;
		}

		UTexture2D* MeshTexture(const FString& File)
		{
			if (UTexture2D** Found = Textures.Find(File))
			{
				return *Found;
			}
			UTexture2D* T = ImportTexture(MeshTextureFile(File), FString(Root) / TEXT("Textures"), TEXT("T_") + FPaths::GetBaseFilename(File), true,
				CutOutTextures.Contains(File) ? CutOutAt : 0.f);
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

		/** A tree's material knows its shape, so each tree has its own. */
		UMaterialInterface* TreeMaterial(const TSharedPtr<FJsonObject>& J, const FString& MeshName, int32 Slot, const FTreeShape& Shape)
		{
			UMaterialInstanceConstant* MI = NewAsset<UMaterialInstanceConstant>(FString(Root) / TEXT("Materials/Instances"),
				FString::Printf(TEXT("MI_%s_%d"), *MeshName, Slot));
			MI->SetParentEditorOnly(Tree);
			FString Texture;
			if (J->TryGetStringField(TEXT("texture"), Texture) && !Texture.IsEmpty())
			{
				if (UTexture2D* T = MeshTexture(Texture))
				{
					MI->SetTextureParameterValueEditorOnly(FMaterialParameterInfo(TEXT("BaseTexture")), T);
				}
			}
			MI->SetVectorParameterValueEditorOnly(FMaterialParameterInfo(TEXT("CrownCentre")), FLinearColor(Shape.Centre.X, Shape.Centre.Y, Shape.Centre.Z));
			MI->SetVectorParameterValueEditorOnly(FMaterialParameterInfo(TEXT("CrownSize")), FLinearColor(Shape.Size.X, Shape.Size.Y, Shape.Size.Z));
			MI->SetScalarParameterValueEditorOnly(FMaterialParameterInfo(TEXT("Skirt")), Shape.Skirt);
			MI->PostEditChange();
			Save(MI);
			return MI;
		}

		UStaticMesh* Mesh(const TSharedPtr<FJsonObject>& Entry)
		{
			TArray<FMeshSection> Sections;
			if (!LoadMeshSections(ExportDir / TEXT("meshes") / Entry->GetStringField(TEXT("file")), Sections))
			{
				return nullptr;
			}

			const TArray<TSharedPtr<FJsonValue>>& Mats = Entry->GetArrayField(TEXT("materials"));
			const FString MeshName = Entry->GetStringField(TEXT("name"));
			// A tree's materials wait until its shape is known. Its few cards gain
			// nothing from Nanite, which would not move them for the shadow either.
			const bool bTree = Tree && IsTree(MeshName);
			TArray<UMaterialInterface*> SlotMaterials;
			bool bNaniteOk = !bTree;
			for (const TSharedPtr<FJsonValue>& V : Mats)
			{
				const FString B = V->AsObject()->GetStringField(TEXT("blend"));
				bNaniteOk &= B == TEXT("opaque") || B == TEXT("masked");
				SlotMaterials.Add(bTree ? nullptr : Material(V->AsObject()));
			}

			FMeshDescription MD;
			FStaticMeshAttributes Attrs(MD);
			Attrs.Register();
			TVertexAttributesRef<FVector3f> Positions = Attrs.GetVertexPositions();
			TVertexInstanceAttributesRef<FVector3f> Normals = Attrs.GetVertexInstanceNormals();
			TVertexInstanceAttributesRef<FVector2f> UVs = Attrs.GetVertexInstanceUVs();
			TVertexInstanceAttributesRef<FVector4f> Colors = Attrs.GetVertexInstanceColors();
			// A tree's second channel is how far a tuft's corner is from its middle.
			UVs.SetNumChannels(bTree ? 2 : 1);
			TPolygonGroupAttributesRef<FName> SlotNames = Attrs.GetPolygonGroupMaterialSlotNames();

			// One polygon group per material: the build gives the n-th group the n-th
			// material, so several sharing one would leave the rest without.
			TMap<uint32, FPolygonGroupID> Groups;
			TArray<uint32> GroupMaterials;
			int32 Triangles = 0;
			for (const FMeshSection& Section : Sections)
			{
				const uint32 MatIndex = Section.Material;
				const uint32 NumV = Section.NumVertices();
				TArray<FVertexInstanceID> Inst;
				Inst.Reserve(NumV);
				for (uint32 V = 0; V < NumV; ++V)
				{
					const FVertexID Vid = MD.CreateVertex();
					Positions[Vid] = Section.Position(V);
					const FVertexInstanceID Iid = MD.CreateVertexInstance(Vid);
					const FVector3f Nrm(Section.Normals[V * 3], Section.Normals[V * 3 + 1], Section.Normals[V * 3 + 2]);
					Normals[Iid] = Nrm.GetSafeNormal(UE_SMALL_NUMBER, FVector3f::ZAxisVector);
					UVs.Set(Iid, 0, Section.UV(V));
					Inst.Add(Iid);
				}
				for (int32 K = 0; K + 2 < Section.Indices.Num(); K += 3)
				{
					const uint32 A = Section.Indices[K], B = Section.Indices[K + 1], C = Section.Indices[K + 2];
					if (!Section.IsTriangle(A, B, C))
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
			const TArray<FTreeTriangle> TreeTriangles = bTree ? TrianglesOf(Sections) : TArray<FTreeTriangle>();
			if (Triangles == 0)
			{
				return nullptr;
			}

			if (bTree)
			{
				const FTreeShape Shape = MeasureTree(TreeTriangles, [&](int32 Material, FVector2f UV)
				{
					FString Texture;
					return Mats.IsValidIndex(Material) && Mats[Material]->AsObject()->TryGetStringField(TEXT("texture"), Texture)
						? MeshPixels(Texture).Alpha(UV) : 1.f;
				});
				// Tufts are drawn with the picture of the crown from above, which the
				// cards that lie flat show: without those there is nothing to draw them with.
				FBox2f Above(ForceInit);
				int32 AboveMaterial = INDEX_NONE;
				for (const FTreeTriangle& T : TreeTriangles)
				{
					const FVector3f Facing = ((T.Position[1] - T.Position[0]) ^ (T.Position[2] - T.Position[0])).GetSafeNormal();
					if (FMath::Abs(Facing.Z) > 0.6f && (AboveMaterial == INDEX_NONE || AboveMaterial == T.Material))
					{
						AboveMaterial = T.Material;
						Above += T.UV[0];
						Above += T.UV[1];
						Above += T.UV[2];
					}
				}
				const TArray<FLeafTuft> Tufts = AboveMaterial != INDEX_NONE && HasRoundCrown(MeshName)
					? PlaceLeafTufts(Shape, GetTypeHash(MeshName)) : TArray<FLeafTuft>();
				for (const FLeafTuft& Tuft : Tufts)
				{
					const FVector3f Outwards = (Tuft.At - Shape.Centre).GetSafeNormal(UE_SMALL_NUMBER, FVector3f::ZAxisVector);
					FVector3f Side, Along;
					Outwards.FindBestAxisVectors(Side, Along);
					float Sin, Cos;
					FMath::SinCos(&Sin, &Cos, Tuft.Turn);
					FVertexInstanceID Corners[4];
					for (int32 Corner = 0; Corner < 4; ++Corner)
					{
						const FVector2f Unit(Corner == 0 || Corner == 3 ? -1.f : 1.f, Corner < 2 ? -1.f : 1.f);
						const FVertexID Vid = MD.CreateVertex();
						// Not quite all at the middle: a triangle without area has no tangents.
						Positions[Vid] = Tuft.At + (Side * Unit.X + Along * Unit.Y) * 0.5f;
						Corners[Corner] = MD.CreateVertexInstance(Vid);
						Normals[Corners[Corner]] = Outwards;
						UVs.Set(Corners[Corner], 0, FVector2f(Unit.X > 0.f ? Above.Max.X : Above.Min.X, Unit.Y > 0.f ? Above.Min.Y : Above.Max.Y));
						UVs.Set(Corners[Corner], 1, FVector2f(Unit.X * Cos - Unit.Y * Sin, Unit.X * Sin + Unit.Y * Cos) * Tuft.Size);
						Colors[Corners[Corner]] = FVector4f(Tuft.Shade, Tuft.Shade, Tuft.Shade, 1.f);
					}
					MD.CreateTriangle(Groups[uint32(AboveMaterial)], { Corners[0], Corners[1], Corners[2] });
					MD.CreateTriangle(Groups[uint32(AboveMaterial)], { Corners[0], Corners[2], Corners[3] });
				}
				UE_LOG(LogBW1Import, Display, TEXT("Tree %s: crown at %s, size %s, skirt %.0f, %d tufts"), *MeshName, *Shape.Centre.ToString(), *Shape.Size.ToString(), Shape.Skirt, Tufts.Num());
				for (int32 S = 0; S < SlotMaterials.Num(); ++S)
				{
					SlotMaterials[S] = TreeMaterial(Mats[S]->AsObject(), MeshName, S, Shape);
				}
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
			// A tuft is all but a point until the material spreads it.
			Src.BuildSettings.bRemoveDegenerates = !bTree;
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

	// The landscape merges its layers through a view whose scene may be gone, and
	// the engine's fog setup reads that scene unless volumetric fog is off.
	if (IConsoleVariable* Fog = IConsoleManager::Get().FindConsoleVariable(TEXT("r.VolumetricFog")))
	{
		Fog->Set(0, ECVF_SetByCode);
	}

	FString ExportDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir(), TEXT("../../local/export"));
	FParse::Value(*Params, TEXT("Export="), ExportDir);
	FString LandName = TEXT("land1");
	FParse::Value(*Params, TEXT("Land="), LandName);
	FString TerrainDir = FPaths::ConvertRelativePathToFull(FPaths::ProjectDir(), TEXT("../../assets/terrain"));
	FParse::Value(*Params, TEXT("Terrain="), TerrainDir);
	const bool bSkipMeshes = FParse::Param(*Params, TEXT("SkipMeshes"));
	// Import only the meshes whose name starts with this, and keep the rest.
	FString OnlyMeshes;
	FParse::Value(*Params, TEXT("Meshes="), OnlyMeshes);
	const bool bTerrainOnly = FParse::Param(*Params, TEXT("TerrainOnly"));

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
	const TArray<TSharedPtr<FJsonValue>>& OriginJson = Land->GetArrayField(TEXT("origin_cm"));
	const TArray<TSharedPtr<FJsonValue>>& PaintJson = Land->GetArrayField(TEXT("paint"));
	if (OriginJson.Num() != 2 || PaintJson.Num() != 2)
	{
		UE_LOG(LogBW1Import, Error, TEXT("land.json is from another version of the exporter: export the land again"));
		return 1;
	}
	const int32 Quads = Size - 1;
	FLandFrame Frame;
	Frame.Origin = FVector2f(float(OriginJson[0]->AsNumber()), float(OriginJson[1]->AsNumber()));
	Frame.Extent = float(Quads * ScaleXY);
	Frame.SeaLevel = float(SeaLevel);
	const FString LandPath = FString(Root) / LandName;

	// The ground. Its materials take a while to compress, so a run that only
	// changes how they are put together keeps the ones already imported.
	const FString GroundPath = FString(Root) / TEXT("Terrain");
	FGround Ground;
	if (bTerrainOnly)
	{
		Ground.Color = LoadObject<UTexture2DArray>(nullptr, *(GroundPath / TEXT("T_GroundColor.T_GroundColor")));
		Ground.Detail = LoadObject<UTexture2DArray>(nullptr, *(GroundPath / TEXT("T_GroundDetail.T_GroundDetail")));
	}
	if (!Ground.Color || !Ground.Detail)
	{
		Ground = ImportGround(TerrainDir, GroundPath);
	}
	UTexture2D* Paint[2] = {};
	for (int32 i = 0; i < 2; ++i)
	{
		Paint[i] = ImportPaint(LandDir / PaintJson[i]->AsObject()->GetStringField(TEXT("file")), LandPath, FString::Printf(TEXT("T_Paint%d"), i));
	}
	const FHeights Heights = ImportHeights(LandDir / Land->GetStringField(TEXT("heightmap")), LandPath, Size, ScaleXY, ScaleZ, Frame.Origin);
	if (!Ground.Color || !Ground.Detail || !Paint[0] || !Paint[1] || !Heights.Texture)
	{
		return 1;
	}
	const FScatter Scatter = MakeScatter(GroundPath, Ground);
	UMaterial* Terrain = MakeTerrainMaterial(LandPath, Ground, Paint[0], Paint[1], Heights, Frame, Scatter);
	// Quick enough to iterate on the ground: the map keeps pointing at the material.
	if (bTerrainOnly)
	{
		return 0;
	}

	FImporter Imp;
	Imp.ExportDir = ExportDir;
	Imp.Masters[int32(EObjectBlend::Opaque)] = MakeObjectMaterial(TEXT("M_Object"), EObjectBlend::Opaque);
	Imp.Masters[int32(EObjectBlend::Masked)] = MakeObjectMaterial(TEXT("M_ObjectMasked"), EObjectBlend::Masked);
	Imp.Masters[int32(EObjectBlend::Translucent)] = MakeObjectMaterial(TEXT("M_ObjectTranslucent"), EObjectBlend::Translucent);
	Imp.Masters[int32(EObjectBlend::Additive)] = MakeObjectMaterial(TEXT("M_ObjectAdditive"), EObjectBlend::Additive);
	MakeCutMaterial();
	Imp.Tree = MakeTreeMaterial(MakeSkyParameters());
	UMaterial* Water = MakeWaterMaterial();
	UMaterial* SkyMaterial = MakeSkyMaterial();
	MakeMoteMaterial();
	MakeBeamMaterial();
	MakeMistMaterial(Heights, Frame.SeaLevel);
	MakeHandMaterial();

	// Meshes: imported, or with -SkipMeshes those of an earlier run.
	TArray<UStaticMesh*> Meshes;
	{
		const TSharedPtr<FJsonValue> MeshIndex = LoadJson(ExportDir / TEXT("meshes/meshes.json"));
		if (!MeshIndex)
		{
			return 1;
		}
		for (const TSharedPtr<FJsonValue>& V : MeshIndex->AsArray())
		{
			for (const TSharedPtr<FJsonValue>& Material : V->AsObject()->GetArrayField(TEXT("materials")))
			{
				FString Texture;
				if (Material->AsObject()->GetStringField(TEXT("blend")) == TEXT("masked") && Material->AsObject()->TryGetStringField(TEXT("texture"), Texture))
				{
					Imp.CutOutTextures.Add(Texture);
				}
			}
		}
		for (const TSharedPtr<FJsonValue>& V : MeshIndex->AsArray())
		{
			const TSharedPtr<FJsonObject> Entry = V->AsObject();
			const int32 Index = int32(Entry->GetNumberField(TEXT("index")));
			if (Meshes.Num() <= Index)
			{
				Meshes.SetNum(Index + 1);
			}
			if (bSkipMeshes || (!OnlyMeshes.IsEmpty() && !Entry->GetStringField(TEXT("name")).StartsWith(OnlyMeshes)))
			{
				const FString Name = FString::Printf(TEXT("SM_%03d_%s"), Index, *Entry->GetStringField(TEXT("name")));
				const FString Path = FString(Root) / TEXT("Meshes") / Name;
				Meshes[Index] = FPackageName::DoesPackageExist(Path) ? LoadObject<UStaticMesh>(nullptr, *(Path + TEXT(".") + Name)) : nullptr;
				continue;
			}
			Meshes[Index] = Imp.Mesh(Entry);
			if (Index % 50 == 0)
			{
				UE_LOG(LogBW1Import, Display, TEXT("Meshes: %d"), Index);
			}
		}
	}

	// Forests: planted from the canopy meshes, which are read again for it so that
	// -SkipMeshes plants them too. Mostly oak, of both kinds.
	TMap<int32, FBW1Forest> Forests;
	{
		const TSharedPtr<FJsonValue> MeshIndex = LoadJson(ExportDir / TEXT("meshes/meshes.json"));
		if (!MeshIndex)
		{
			return 1;
		}
		const TArray<TSharedPtr<FJsonValue>>& Entries = MeshIndex->AsArray();
		TArray<int32> Kinds;
		for (const TCHAR* Kind : { TEXT("T_OAK"), TEXT("T_OAK"), TEXT("T_OAK_A"), TEXT("T_BEECH"), TEXT("T_BIRCH") })
		{
			for (const TSharedPtr<FJsonValue>& V : Entries)
			{
				if (V->AsObject()->GetStringField(TEXT("name")) == Kind)
				{
					Kinds.Add(int32(V->AsObject()->GetNumberField(TEXT("index"))));
				}
			}
		}
		for (const TSharedPtr<FJsonValue>& V : Entries)
		{
			const TSharedPtr<FJsonObject> Entry = V->AsObject();
			TArray<FMeshSection> Sections;
			if (Kinds.Num() > 0 && Entry->GetStringField(TEXT("name")).StartsWith(TEXT("F_FOREST"))
				&& LoadMeshSections(ExportDir / TEXT("meshes") / Entry->GetStringField(TEXT("file")), Sections))
			{
				const int32 Index = int32(Entry->GetNumberField(TEXT("index")));
				const FBW1Forest& Forest = Forests.Add(Index, PlantForest(TrianglesOf(Sections), Kinds, Index));
				UE_LOG(LogBW1Import, Display, TEXT("Forest %s: %d trees"), *Entry->GetStringField(TEXT("name")), Forest.Trees.Num());
			}
		}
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

	// The map.
	UWorld* World = UEditorLoadingAndSavingUtils::NewBlankMap(false);
	if (!World)
	{
		UE_LOG(LogBW1Import, Error, TEXT("Could not create a map"));
		return 1;
	}
	ULandscapeEditorSubsystem* LandscapeEd = GEditor->GetEditorSubsystem<ULandscapeEditorSubsystem>();
	const int32 QuadsPerSection = 63, SectionsPerComponent = 2;
	const int32 Components = Quads / (QuadsPerSection * SectionsPerComponent);
	const FVector Centre(Frame.Origin.X + Frame.Extent * 0.5, Frame.Origin.Y + Frame.Extent * 0.5, 0.0);
	ALandscape* Landscape = LandscapeEd->CreateLandscape(Centre, FRotator::ZeroRotator, FVector(ScaleXY, ScaleXY, ScaleZ),
		FIntPoint(Components, Components), SectionsPerComponent, QuadsPerSection, Terrain, 2);
	if (!Landscape)
	{
		UE_LOG(LogBW1Import, Error, TEXT("CreateLandscape failed"));
		return 1;
	}
	Landscape->SetActorLabel(TEXT("Island"));
	LandscapeEd->ImportHeightmapFromFile(Landscape, TEXT("Layer"), LandDir / Land->GetStringField(TEXT("heightmap")));

	// Edit layers merge on the GPU, normally on the editor's tick. Run that now
	// so the saved components hold the real heights (needs -AllowCommandletRendering).
	Landscape->ForceLayersFullUpdate();
	Landscape->ForceUpdateLayersContent();
	FlushRenderingCommands();
	{
		const FBox Bounds = Landscape->GetComponentsBoundingBox(true);
		UE_LOG(LogBW1Import, Display, TEXT("Landscape bounds X %.0f..%.0f Y %.0f..%.0f Z %.0f..%.0f cm"),
			Bounds.Min.X, Bounds.Max.X, Bounds.Min.Y, Bounds.Max.Y, Bounds.Min.Z, Bounds.Max.Z);
	}

	// The sky at the game's time of day: sun, moon, stars, air, clouds and haze, all
	// dynamic. It stands at sea level, which is where its haze is thickest.
	ABW1Sky* Sky = World->SpawnActor<ABW1Sky>(FVector(0, 0, SeaLevel), FRotator::ZeroRotator);
	Sky->SetActorLabel(TEXT("Sky"));
	Sky->DomeMaterial = SkyMaterial;
	Sky->Dome->SetMaterial(0, SkyMaterial);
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
	Mirror->SeaLevel = float(SeaLevel);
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
	Mirror->Forests = Forests;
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
