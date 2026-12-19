// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#include "Misc/AutomationTest.h"

#if WITH_AUTOMATION_TESTS

#include "Vibe3D/UModelingService.h"
#include "AssetCompilingManager.h"
#include "Components/DynamicMeshComponent.h"
#include "Components/SkeletalMeshComponent.h"
#include "DynamicMesh/DynamicMesh3.h"
#include "EditorAssetLibrary.h"
#include "Editor.h"
#include "Engine/SkeletalMesh.h"
#include "Animation/MorphTarget.h"
#include "Animation/Skeleton.h"
#include "GameFramework/Actor.h"
#include "EngineUtils.h"
#include "GeometryScript/GeometryScriptTypes.h"
#include "GeometryScript/MeshAssetFunctions.h"
#include "GeometryScript/MeshBasicEditFunctions.h"
#include "GeometryScript/MeshPrimitiveFunctions.h"
#include "GeometryScript/SceneUtilityFunctions.h"
#include "Materials/Material.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "Misc/Parse.h"
#include "UDynamicMesh.h"

// Regression for the help text: what the posed read leaves out versus the native component copy, which
// reversed duplicate faces GeometryScript refuses, and that two-sidedness lives on the material. Fixture: one unsaved
// skeletal mesh under a fresh unique root, one transient actor, transient materials. Nothing outside that root is touched,
// and cleanup deletes only the exact objects this test made (refused when anything else, or anything on disk, is there).
// Engine anchors (UE 5.9): SceneComponentToDynamicMesh.cpp 517-529 (SourceModel path poses with ActiveMorphTargets),
// MeshBasicEditFunctions.cpp 260-280 (AddTrianglesToMesh reports a refused triangle as -1).

namespace
{
	constexpr double kFlapSplitY = 120.0; // body box spans Y -50..50, flap box Y 175..225
	constexpr double kMorphDeltaZ = 10.0;

	double MinZ(const UE::Geometry::FDynamicMesh3& M, bool bFlap)
	{
		double Z = TNumericLimits<double>::Max();
		for (const int32 Vid : M.VertexIndicesItr())
		{
			const FVector3d P = M.GetVertex(Vid);
			if ((P.Y > kFlapSplitY) == bFlap) { Z = FMath::Min(Z, P.Z); }
		}
		return Z;
	}

	double MinZ(UDynamicMesh* Mesh, bool bFlap)
	{
		double Z = TNumericLimits<double>::Max();
		if (Mesh) { Mesh->ProcessMesh([&](const UE::Geometry::FDynamicMesh3& M) { Z = MinZ(M, bFlap); }); }
		return Z;
	}

	/**
	 * Everything this test owns, cleaned once on every exit path (early returns included): its own handles and actor
	 * (no session-wide reset), then, once the save was attempted, the exact unsaved fixture objects under Root. The
	 * deletion is refused when anything else, or anything on disk, is under Root.
	 */
	struct FOwnedFixture
	{
		FAutomationTestBase& Test;
		const FString Root;
		const FString MeshPath;
		bool bAssetsMayExist = false;
		bool bCleaned = false;
		TArray<int32> Handles;
		TWeakObjectPtr<AActor> Actor;

		FOwnedFixture(FAutomationTestBase& InTest, const FString& InRoot, const FString& InMeshPath) : Test(InTest), Root(InRoot), MeshPath(InMeshPath) {}
		~FOwnedFixture() { Cleanup(); }

		void Cleanup()
		{
			if (bCleaned) { return; }
			bCleaned = true;
			if (AActor* A = Actor.Get()) { A->Destroy(); }
			Actor.Reset();
			for (const int32 Handle : Handles) { UModelingService::ReleaseMesh(Handle); }
			Handles.Reset();
			if (!bAssetsMayExist) { return; }
			FAssetCompilingManager::Get().FinishAllCompilation();
			USkeletalMesh* SK = FindObject<USkeletalMesh>(nullptr, *(MeshPath + TEXT(".SK_GeoHelp")));
			USkeleton* Skel = SK ? SK->GetSkeleton() : FindObject<USkeleton>(nullptr, *(MeshPath + TEXT("_Skeleton.SK_GeoHelp_Skeleton")));
			TSet<FString> Expected;
			TArray<UObject*> ToDelete;
			if (SK) { Expected.Add(SK->GetPathName()); ToDelete.Add(SK); }
			if (Skel && Skel->GetPathName().StartsWith(Root + TEXT("/"))) { Expected.Add(Skel->GetPathName()); ToDelete.Add(Skel); }
			const TArray<FString> Listed = UEditorAssetLibrary::ListAssets(Root, true, false);
			bool bOwned = Listed.Num() == Expected.Num();
			for (const FString& Path : Listed)
			{
				bOwned &= Expected.Contains(Path) && !FPackageName::DoesPackageExist(FPackageName::ObjectPathToPackageName(Path));
			}
			if (!bOwned)
			{
				Test.AddError(FString::Printf(TEXT("CLEANUP REFUSED under %s: listed [%s]"), *Root, *FString::Join(Listed, TEXT(", "))));
				return;
			}
			if (ToDelete.Num() > 0) { Test.TestTrue(TEXT("fixture objects deleted"), UEditorAssetLibrary::DeleteLoadedAssets(ToDelete)); }
			Test.TestEqual(TEXT("nothing left under the fixture root"), UEditorAssetLibrary::ListAssets(Root, true, false).Num(), 0);
			Test.TestFalse(TEXT("nothing written to disk"), FPackageName::DoesPackageExist(MeshPath));
		}
	};
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVibe3DModelingGeoHelpTest, "Vibe3D.Modeling.GeoHelpBoundaries",
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter)
bool FVibe3DModelingGeoHelpTest::RunTest(const FString&)
{
	// Spawns an actor in the editor world: run only in an unattended, isolated editor started with -Vibe3DGeoHelp.
	if (!FApp::IsUnattended() || !FParse::Param(FCommandLine::Get(), TEXT("Vibe3DGeoHelp")))
	{
		AddInfo(TEXT("SKIPPED: needs an unattended isolated editor launched with -Vibe3DGeoHelp"));
		return true;
	}
	const FString Tag = FGuid::NewGuid().ToString(EGuidFormats::Digits).Left(12);
	const FString Root = FString(TEXT("/Game/Developers/Vibe3DGeoHelp_")) + Tag;
	const FString MeshPath = Root / TEXT("SK_GeoHelp");
	const FString Label = FString(TEXT("Vibe3DGeoHelp_")) + Tag;
	const FName Morph(TEXT("GeoHelpPush"));
	UWorld* World = GEditor ? GEditor->GetEditorWorldContext().World() : nullptr;
	if (!TestNotNull(TEXT("editor world"), World)) { return false; }

	// Preflight: the root, both packages and the label must be unused, or nothing is created.
	if (UEditorAssetLibrary::DoesDirectoryExist(Root) || FPackageName::DoesPackageExist(MeshPath) || FPackageName::DoesPackageExist(MeshPath + TEXT("_Skeleton"))
		|| FindPackage(nullptr, *MeshPath) || FindPackage(nullptr, *(MeshPath + TEXT("_Skeleton"))))
	{
		AddError(TEXT("PREFLIGHT: fixture root already in use: ") + Root);
		return false;
	}
	for (TActorIterator<AActor> It(World); It; ++It)
	{
		if (It->GetActorLabel() == Label) { AddError(TEXT("PREFLIGHT: label in use: ") + Label); return false; }
	}
	AddInfo(TEXT("GEOHELP fixture root ") + Root);

	FOwnedFixture Owned(*this, Root, MeshPath);
	TArray<int32>& Handles = Owned.Handles;
	// --- Fixture: body box (bone root, weight 1) + flap box (bone flap, weight 1; root 0). -----------------------------
	const FModelingResult Created = UModelingService::CreateMesh();
	if (!TestTrue(TEXT("fixture handle created"), Created.bSuccess && UModelingService::GetDynamicMesh(Created.Handle) != nullptr)) { return false; }
	const int32 H = Created.Handle;
	Handles.Add(H);
	FGeometryScriptPrimitiveOptions Prim;
	UGeometryScriptLibrary_MeshPrimitiveFunctions::AppendBox(UModelingService::GetDynamicMesh(H), Prim, FTransform::Identity, 100.f, 100.f, 100.f, 0, 0, 0, EGeometryScriptPrimitiveOriginMode::Base);
	UGeometryScriptLibrary_MeshPrimitiveFunctions::AppendBox(UModelingService::GetDynamicMesh(H), Prim, FTransform(FVector(0, 200, 0)), 50.f, 50.f, 50.f, 0, 0, 0, EGeometryScriptPrimitiveOriginMode::Base);
	TestEqual(TEXT("select_connected grabs the flap"), UModelingService::SelectConnected(H, TEXT("flap"), FVector(0, 200, 25)), 12);
	FModelingBoneDef BoneRoot; BoneRoot.Name = TEXT("root");
	FModelingBoneDef BoneFlap; BoneFlap.Name = TEXT("flap"); BoneFlap.ParentName = TEXT("root"); BoneFlap.Transform = FTransform(FVector(0, 175, 0));
	TestTrue(TEXT("bones created"), UModelingService::CreateBones(H, { BoneRoot, BoneFlap }).bSuccess);
	TestTrue(TEXT("flap bound"), UModelingService::BindSelectionToBone(H, TEXT("flap"), TEXT("flap"), 1.f).bSuccess);
	Owned.bAssetsMayExist = true;   // from here every exit path deletes the exact fixture objects
	const FModelingResult Saved = UModelingService::SaveMeshToSkeletalMesh(H, MeshPath, TEXT(""), /*bReplaceExisting*/ false, /*bSaveAsset*/ false);
	TestTrue(FString::Printf(TEXT("unsaved skeletal fixture: %s"), *Saved.Message), Saved.bSuccess);
	USkeletalMesh* SK = FindObject<USkeletalMesh>(nullptr, *(MeshPath + TEXT(".SK_GeoHelp")));
	if (!TestNotNull(TEXT("fixture mesh in memory"), SK)) { return false; }

	// Morph with a known delta: +10 Z on every flap vertex, 0 on the body (vertex IDs from the asset's own LOD0 read).
	const FModelingResult MorphRead = UModelingService::LoadMeshFromSkeletalMesh(MeshPath, 0);
	if (MorphRead.bSuccess) { Handles.Add(MorphRead.Handle); }
	UDynamicMesh* MorphMesh = MorphRead.bSuccess ? UModelingService::GetDynamicMesh(MorphRead.Handle) : nullptr;
	if (!TestNotNull(FString::Printf(TEXT("morph source read: %s"), *MorphRead.Message), MorphMesh)) { return false; }
	int32 FlapVerts = 0;
	MorphMesh->EditMesh([&](UE::Geometry::FDynamicMesh3& M)
	{
		for (const int32 Vid : M.VertexIndicesItr())
		{
			const FVector3d P = M.GetVertex(Vid);
			if (P.Y > kFlapSplitY) { M.SetVertex(Vid, P + FVector3d(0, 0, kMorphDeltaZ)); ++FlapVerts; }
		}
	});
	TestTrue(TEXT("flap has vertices to morph"), FlapVerts > 0);
	FGeometryScriptCopyMorphTargetToAssetOptions MorphOpts;
	MorphOpts.bEmitTransaction = false;
	EGeometryScriptOutcomePins Outcome = EGeometryScriptOutcomePins::Failure;
	UGeometryScriptLibrary_StaticMeshFunctions::CopyMorphTargetToSkeletalMesh(MorphMesh, SK, Morph, MorphOpts, FGeometryScriptMeshWriteLOD(), Outcome);
	FAssetCompilingManager::Get().FinishAllCompilation();
	TestTrue(TEXT("morph written"), Outcome == EGeometryScriptOutcomePins::Success);
	const UMorphTarget* MorphObj = SK->FindMorphTarget(Morph);
	if (!TestNotNull(TEXT("morph target on the asset"), MorphObj)) { return false; }

	// One component, no leader, reference pose; morph driven by SetMorphTarget and refreshed into ActiveMorphTargets.
	AActor* Actor = World->SpawnActor<AActor>(FVector(1000, 0, 0), FRotator::ZeroRotator);
	if (!TestNotNull(TEXT("fixture actor spawned"), Actor)) { return false; }
	Owned.Actor = Actor;
	USkeletalMeshComponent* Comp = NewObject<USkeletalMeshComponent>(Actor, TEXT("GeoSkel"), RF_Transient);
	Actor->SetRootComponent(Comp);
	Comp->SetSkinnedAssetAndUpdate(SK);
	Comp->RegisterComponent();
	Actor->SetActorLabel(Label);

	const auto ActiveWeight = [&]() -> float
	{
		for (const TPair<const UMorphTarget*, int32>& Pair : Comp->ActiveMorphTargets)
		{
			if (Pair.Key == MorphObj && Comp->MorphTargetWeights.IsValidIndex(Pair.Value)) { return Comp->MorphTargetWeights[Pair.Value]; }
		}
		return -1.f; // not active
	};
	const auto ReadBoth = [&](float Weight, double& OutVibeFlap, double& OutNativeFlap, double& OutNativeBody, int32& OutVibeVerts, int32& OutNativeVerts) -> float
	{
		Comp->SetMorphTarget(Morph, Weight, /*bRemoveZeroWeight*/ false);
		Comp->InitializeAnimScriptInstance(true); // ends in RefreshMorphTargets (SkeletalMeshComponent.cpp ~1413)
		const float Active = ActiveWeight();
		const FModelingResult Vibe = UModelingService::LoadMeshFromSkinnedComponent(Label, TEXT("GeoSkel"), false, 0, /*bPreferPlayWorld*/ false);
		TestTrue(FString::Printf(TEXT("w=%.0f posed read: %s"), Weight, *Vibe.Message), Vibe.bSuccess);
		if (Vibe.bSuccess) { Handles.Add(Vibe.Handle); }
		OutVibeFlap = Vibe.bSuccess ? MinZ(UModelingService::GetDynamicMesh(Vibe.Handle), true) : TNumericLimits<double>::Max();
		OutVibeVerts = Vibe.VertexCount;
		UDynamicMesh* Native = NewObject<UDynamicMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		FGeometryScriptCopyMeshFromComponentOptions Opts;
		Opts.RequestedLOD.LODType = EGeometryScriptLODType::SourceModel;
		Opts.RequestedLOD.LODIndex = 0;
		FTransform LocalToWorld;
		EGeometryScriptOutcomePins NativeOutcome = EGeometryScriptOutcomePins::Failure;
		UGeometryScriptLibrary_SceneUtilityFunctions::CopyMeshFromComponent(Comp, Native, Opts, false, LocalToWorld, NativeOutcome);
		TestTrue(FString::Printf(TEXT("w=%.0f native SourceModel copy"), Weight), NativeOutcome == EGeometryScriptOutcomePins::Success);
		OutNativeFlap = MinZ(Native, true);
		OutNativeBody = MinZ(Native, false);
		OutNativeVerts = Native->GetMeshRef().VertexCount();
		AddInfo(FString::Printf(TEXT("GEOHELP w=%.0f active=%.3f vibeFlapMinZ=%.3f nativeFlapMinZ=%.3f nativeBodyMinZ=%.3f vibeVerts=%d nativeVerts=%d"),
			Weight, Active, OutVibeFlap, OutNativeFlap, OutNativeBody, OutVibeVerts, OutNativeVerts));
		return Active;
	};

	double VF0, NF0, NB0, VF1, NF1, NB1; int32 VV0, NV0, VV1, NV1;
	const float Active0 = ReadBoth(0.f, VF0, NF0, NB0, VV0, NV0);
	TestTrue(TEXT("w=0 control: morph not applied by either path"), FMath::IsNearlyEqual(VF0, 0.0, 0.01) && FMath::IsNearlyEqual(NF0, 0.0, 0.01) && Active0 <= 0.f);
	const float Active1 = ReadBoth(1.f, VF1, NF1, NB1, VV1, NV1);
	TestTrue(FString::Printf(TEXT("w=1 morph really active on the component (weight %.3f)"), Active1), FMath::IsNearlyEqual(Active1, 1.f, 1e-4f));
	TestTrue(TEXT("w=1 native SourceModel copy applies the +10 flap delta"), FMath::IsNearlyEqual(NF1, kMorphDeltaZ, 0.01));
	TestTrue(TEXT("w=1 native body (delta 0) unchanged"), FMath::IsNearlyEqual(NB1, 0.0, 0.01));
	TestTrue(TEXT("w=1 LoadMeshFromSkinnedComponent is bone-only: flap stays at the reference height"), FMath::IsNearlyEqual(VF1, 0.0, 0.01));

	// --- AddTrianglesToMesh: reversed duplicate on shared vertices refused (-1); same winding on separate vertices kept. --
	const FModelingResult TopoCreated = UModelingService::CreateMesh();
	UDynamicMesh* TM = TopoCreated.bSuccess ? UModelingService::GetDynamicMesh(TopoCreated.Handle) : nullptr;
	if (TM) { Handles.Add(TopoCreated.Handle); }
	if (!TestNotNull(TEXT("topology handle created"), TM)) { return false; }
	int32 V[6];
	for (int32 i = 0; i < 6; ++i)
	{
		const FVector P = (i % 3 == 0) ? FVector::ZeroVector : (i % 3 == 1 ? FVector(100, 0, 0) : FVector(0, 100, 0));
		UGeometryScriptLibrary_MeshBasicEditFunctions::AddVertexToMesh(TM, P, V[i]);
	}
	FGeometryScriptTriangleList Shared; Shared.Reset();
	Shared.List->Add(FIntVector(V[0], V[1], V[2]));
	Shared.List->Add(FIntVector(V[0], V[2], V[1]));
	FGeometryScriptIndexList SharedIdx;
	UGeometryScriptDebug* Debug = NewObject<UGeometryScriptDebug>(GetTransientPackage(), NAME_None, RF_Transient);
	AddExpectedError(TEXT("duplicate of an existing Triangle"), EAutomationExpectedErrorFlags::Contains, 1); // engine logs the refusal
	UGeometryScriptLibrary_MeshBasicEditFunctions::AddTrianglesToMesh(TM, Shared, SharedIdx, 0, false, Debug);
	const bool bSharedOk = SharedIdx.List.IsValid() && SharedIdx.List->Num() == 2;
	TestTrue(TEXT("shared: first face added"), bSharedOk && (*SharedIdx.List)[0] >= 0);
	TestTrue(TEXT("shared: reversed duplicate refused as -1"), bSharedOk && (*SharedIdx.List)[1] == -1);
	TestTrue(TEXT("shared: refusal reported on Debug"), Debug->Messages.Num() >= 1);
	TestEqual(TEXT("shared: one triangle in the mesh"), TM->GetTriangleCount(), 1);
	FGeometryScriptTriangleList Separate; Separate.Reset();
	Separate.List->Add(FIntVector(V[3], V[5], V[4]));
	FGeometryScriptIndexList SeparateIdx;
	UGeometryScriptLibrary_MeshBasicEditFunctions::AddTrianglesToMesh(TM, Separate, SeparateIdx);
	TestTrue(TEXT("separate-vertex reversed face accepted"), SeparateIdx.List.IsValid() && SeparateIdx.List->Num() == 1 && (*SeparateIdx.List)[0] >= 0);
	TestEqual(TEXT("separate: two triangles in the mesh"), TM->GetTriangleCount(), 2);

	// --- Two-sidedness is a material flag: one face, transient material TwoSided true vs false control. -----------------
	UE::Geometry::FDynamicMesh3 Face;
	Face.AppendTriangle(Face.AppendVertex(FVector3d(0, 0, 0)), Face.AppendVertex(FVector3d(100, 0, 0)), Face.AppendVertex(FVector3d(0, 100, 0)));
	UMaterial* TwoSidedMat = NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient);
	TwoSidedMat->TwoSided = true;
	UMaterial* OneSidedMat = NewObject<UMaterial>(GetTransientPackage(), NAME_None, RF_Transient);
	OneSidedMat->TwoSided = false;
	UDynamicMeshComponent* FaceTwo = NewObject<UDynamicMeshComponent>(Actor, NAME_None, RF_Transient);
	UDynamicMeshComponent* FaceOne = NewObject<UDynamicMeshComponent>(Actor, NAME_None, RF_Transient);
	FaceTwo->SetMesh(UE::Geometry::FDynamicMesh3(Face));
	FaceOne->SetMesh(UE::Geometry::FDynamicMesh3(Face));
	FaceTwo->SetMaterial(0, TwoSidedMat);
	FaceOne->SetMaterial(0, OneSidedMat);
	TestEqual(TEXT("single face"), FaceTwo->GetDynamicMesh()->GetTriangleCount(), 1);
	TestTrue(TEXT("single face with TwoSided material reports two-sided"), FaceTwo->GetMaterial(0) == TwoSidedMat && FaceTwo->GetMaterial(0)->IsTwoSided());
	TestTrue(TEXT("control: TwoSided=false material reports one-sided"), FaceOne->GetMaterial(0) == OneSidedMat && !FaceOne->GetMaterial(0)->IsTwoSided());

	// --- Cleanup: only the exact objects made here, only when nothing else and nothing on disk is under the root. --------
	Owned.Cleanup();
	return true;
}

#endif // WITH_AUTOMATION_TESTS
