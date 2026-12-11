// A mesh the bridge poses every frame (the hand, animated villagers): drawn as a
// dynamic mesh whose vertices move from one game frame's pose to the next.
#pragma once

#include "CoreMinimal.h"
#include "BW1Bridge.h"

class UDynamicMeshComponent;
class UMaterialInterface;
class USceneComponent;

class BW1_API FBW1PosedMesh
{
public:
	/**
	 * Take the pose of a new game frame. It is then shown moving there from where it
	 * is shown now (see Pose). With no vertices it is hidden. The triangles are built
	 * again only when the mesh or the topology changes, and then Material is used.
	 *
	 * With an Anchor, the pose is kept as it is about that place in the world, and
	 * drawn about wherever SetPlace puts that place: for what the game puts where
	 * we can put it sooner (the hand, under the mouse).
	 */
	void Apply(USceneComponent* Parent, int32 Mesh, uint32 Topology, TConstArrayView<FBW1HandVertexRaw> Vertices,
		TConstArrayView<uint32> Indices, TFunctionRef<UMaterialInterface*()> Material, const FTransform* Anchor = nullptr);
	/** Show it Alpha of the way from where it was to the pose of the last Apply. */
	void Pose(float Alpha);
	/** Stop moving: show the last pose as it is from now on. */
	void Settle();
	/** Where the anchor of the last Apply is now. Nothing to a pose that has none. */
	void SetPlace(const FTransform& Place);
	bool IsAnchored() const { return bAnchored; }
	/** The middle of what is shown now, in the world. */
	FVector GetShownCentre() const;
	void Destroy();
	bool IsShown() const;
	/** Drawn over the world, which never hides it (see ABW1World's camera). */
	void SetOnTop(bool bOnTop);

private:
	UDynamicMeshComponent* Component = nullptr;
	bool bOnTop = false;
	/** What the triangles are made of now: its mesh index and the game's topology number. */
	int32 Mesh = INDEX_NONE;
	uint32 Topology = 0;
	/** Which of the game's vertices each of the drawn mesh's vertices is. */
	TArray<int32> Source;
	/** The game's vertices in the frame before last (as shown then), in the last, and as shown now. */
	TArray<FBW1HandVertexRaw> From;
	TArray<FBW1HandVertexRaw> To;
	TArray<FBW1HandVertexRaw> Shown;
	/** They are about an anchor (see Apply), not in the world. */
	bool bAnchored = false;
};
