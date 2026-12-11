#include "BW1Posed.h"
#include "Components/DynamicMeshComponent.h"
#include "DynamicMesh/DynamicMesh3.h"
#include "DynamicMesh/DynamicMeshAttributeSet.h"

void FBW1PosedMesh::Apply(USceneComponent* Parent, int32 InMesh, uint32 InTopology, TConstArrayView<FBW1HandVertexRaw> InVertices,
	TConstArrayView<uint32> Indices, TFunctionRef<UMaterialInterface*()> Material, const FTransform* Anchor)
{
	using namespace UE::Geometry;
	TConstArrayView<FBW1HandVertexRaw> Vertices = InVertices;
	TArray<FBW1HandVertexRaw> About;
	if (Anchor)
	{
		About = InVertices;
		for (FBW1HandVertexRaw& V : About)
		{
			const FVector At = Anchor->InverseTransformPosition(FVector(V.Position[0], V.Position[1], V.Position[2]));
			const FVector Normal = Anchor->InverseTransformVectorNoScale(FVector(V.Normal[0], V.Normal[1], V.Normal[2]));
			for (int32 K = 0; K < 3; ++K)
			{
				V.Position[K] = float(At[K]);
				V.Normal[K] = float(Normal[K]);
			}
		}
		Vertices = About;
	}
	if (Vertices.IsEmpty() || Indices.Num() < 3)
	{
		if (Component)
		{
			Component->SetVisibility(false);
		}
		From.Reset();
		To.Reset();
		Shown.Reset();
		return;
	}
	const bool bNew = !Component;
	if (!Component)
	{
		Component = NewObject<UDynamicMeshComponent>(Parent->GetOwner());
		Component->SetupAttachment(Parent);
		Component->SetMobility(EComponentMobility::Movable);
		Component->SetCollisionEnabled(ECollisionEnabled::NoCollision);
		Component->SetFirstPersonPrimitiveType(bOnTop ? EFirstPersonPrimitiveType::FirstPerson : EFirstPersonPrimitiveType::None);
		Component->RegisterComponent();
	}
	// Moving on from where it is shown, unless it was not there to move from.
	// Nor does it move between the world and an anchor: it is then drawn anew.
	const bool bRebuild = bNew || InMesh != Mesh || InTopology != Topology || Shown.Num() != Vertices.Num();
	const bool bMoves = !bRebuild && Component->IsVisible() && bAnchored == (Anchor != nullptr);
	bAnchored = Anchor != nullptr;
	if (!bAnchored)
	{
		Component->SetRelativeTransform(FTransform::Identity);
	}
	if (!bMoves && !bRebuild)
	{
		Shown = Vertices;
	}
	if (bRebuild)
	{
		// The game's triangles share their corners. Where more than two of them meet
		// at an edge, which a dynamic mesh cannot hold, a triangle gets corners of
		// its own.
		FDynamicMesh3 Built;
		Built.EnableAttributes();
		FDynamicMeshUVOverlay* UVs = Built.Attributes()->PrimaryUV();
		FDynamicMeshNormalOverlay* Normals = Built.Attributes()->PrimaryNormals();
		Source.Reset();
		// Each vertex has its own UV and normal, with the same id as the vertex.
		const auto Add = [&](int32 Game)
		{
			const FBW1HandVertexRaw& V = Vertices[Game];
			Source.Add(Game);
			UVs->AppendElement(FVector2f(V.UV[0], V.UV[1]));
			Normals->AppendElement(FVector3f(V.Normal[0], V.Normal[1], V.Normal[2]));
			return Built.AppendVertex(FVector3d(V.Position[0], V.Position[1], V.Position[2]));
		};
		TArray<int32> Shared;
		Shared.Init(INDEX_NONE, Vertices.Num());
		for (int32 i = 0; i + 2 < Indices.Num(); i += 3)
		{
			const int32 Corners[3] = { int32(Indices[i]), int32(Indices[i + 1]), int32(Indices[i + 2]) };
			if (!Vertices.IsValidIndex(Corners[0]) || !Vertices.IsValidIndex(Corners[1]) || !Vertices.IsValidIndex(Corners[2])
				|| Corners[0] == Corners[1] || Corners[1] == Corners[2] || Corners[0] == Corners[2])
			{
				continue;
			}
			FIndex3i Ids;
			for (int32 K = 0; K < 3; ++K)
			{
				int32& Id = Shared[Corners[K]];
				Ids[K] = Id = Id == INDEX_NONE ? Add(Corners[K]) : Id;
			}
			int32 Triangle = Built.AppendTriangle(Ids);
			if (Triangle < 0)
			{
				Ids = FIndex3i(Add(Corners[0]), Add(Corners[1]), Add(Corners[2]));
				Triangle = Built.AppendTriangle(Ids);
			}
			if (Triangle >= 0)
			{
				UVs->SetTriangle(Triangle, Ids);
				Normals->SetTriangle(Triangle, Ids);
			}
		}
		Component->SetMaterial(0, Material());
		Component->SetMesh(MoveTemp(Built));
		Mesh = InMesh;
		Topology = InTopology;
		Shown = Vertices;
	}
	From = Shown;
	To = Vertices;
	Component->SetVisibility(true);
}

void FBW1PosedMesh::SetOnTop(bool bInOnTop)
{
	bOnTop = bInOnTop;
	if (Component)
	{
		Component->SetFirstPersonPrimitiveType(bOnTop ? EFirstPersonPrimitiveType::FirstPerson : EFirstPersonPrimitiveType::None);
	}
}

void FBW1PosedMesh::Pose(float Alpha)
{
	using namespace UE::Geometry;
	if (!Component || !Component->IsVisible() || To.Num() != From.Num() || To.IsEmpty())
	{
		return;
	}
	Shown.SetNum(To.Num());
	for (int32 i = 0; i < To.Num(); ++i)
	{
		const FBW1HandVertexRaw& A = From[i];
		const FBW1HandVertexRaw& B = To[i];
		FBW1HandVertexRaw& V = Shown[i];
		FVector3f Normal;
		for (int32 K = 0; K < 3; ++K)
		{
			V.Position[K] = FMath::Lerp(A.Position[K], B.Position[K], Alpha);
			Normal[K] = FMath::Lerp(A.Normal[K], B.Normal[K], Alpha);
		}
		Normal.Normalize();
		V.Normal[0] = Normal.X;
		V.Normal[1] = Normal.Y;
		V.Normal[2] = Normal.Z;
		V.UV[0] = B.UV[0];
		V.UV[1] = B.UV[1];
	}
	FDynamicMesh3* Built = Component->GetMesh();
	if (!Built || Built->MaxVertexID() != Source.Num())
	{
		return;
	}
	FDynamicMeshNormalOverlay* Normals = Built->Attributes()->PrimaryNormals();
	for (int32 Id = 0; Id < Source.Num(); ++Id)
	{
		const FBW1HandVertexRaw& V = Shown[Source[Id]];
		Built->SetVertex(Id, FVector3d(V.Position[0], V.Position[1], V.Position[2]));
		Normals->SetElement(Id, FVector3f(V.Normal[0], V.Normal[1], V.Normal[2]));
	}
	// Moves the vertices and normals it is drawn with, and its bounds.
	Component->FastNotifyPositionsUpdated(/*bNormals=*/true);
}

void FBW1PosedMesh::Settle()
{
	From = To;
}

void FBW1PosedMesh::SetPlace(const FTransform& Place)
{
	if (Component && bAnchored)
	{
		Component->SetRelativeTransform(Place);
	}
}

FVector FBW1PosedMesh::GetShownCentre() const
{
	const TArray<FBW1HandVertexRaw>& Vertices = Shown.Num() == To.Num() ? Shown : To;
	FVector Sum = FVector::ZeroVector;
	for (const FBW1HandVertexRaw& V : Vertices)
	{
		Sum += FVector(V.Position[0], V.Position[1], V.Position[2]);
	}
	const FVector Centre = Vertices.IsEmpty() ? Sum : Sum / Vertices.Num();
	return Component ? Component->GetRelativeTransform().TransformPosition(Centre) : Centre;
}

void FBW1PosedMesh::Destroy()
{
	if (Component)
	{
		Component->DestroyComponent();
		Component = nullptr;
	}
}

bool FBW1PosedMesh::IsShown() const
{
	return Component && Component->IsVisible();
}
