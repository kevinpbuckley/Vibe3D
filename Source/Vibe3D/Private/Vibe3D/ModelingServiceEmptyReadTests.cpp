// Copyright Buckley Builds LLC 2026 All Rights Reserved.

#include "Misc/AutomationTest.h"

#if WITH_AUTOMATION_TESTS

#include "Vibe3D/UModelingService.h"
#include "Animation/SkeletalMeshActor.h"
#include "AssetCompilingManager.h"
#include "Components/SkeletalMeshComponent.h"
#include "Editor.h"
#include "EditorAssetLibrary.h"
#include "Engine/SkeletalMesh.h"
#include "Engine/World.h"
#include "GeometryScript/GeometryScriptTypes.h"
#include "GeometryScript/MeshAssetFunctions.h"
#include "GeometryScript/MeshPrimitiveFunctions.h"
#include "GeometryScript/SceneUtilityFunctions.h"
#include "HAL/FileManager.h"
#include "HAL/PlatformTime.h"
#include "Misc/App.h"
#include "Misc/CommandLine.h"
#include "Misc/Guid.h"
#include "Misc/PackageName.h"
#include "PlayInEditorDataTypes.h"
#include "Settings/LevelEditorPlaySettings.h"
#include "UDynamicMesh.h"
#include "UObject/Package.h"
#include "UObject/UObjectIterator.h"

// Regression tests for LoadMeshFromSkeletalMesh reads that return nothing usable:
// - a LOD with zero vertices was reported as a successful load and kept a session handle;
// - during Play In Editor the editor asset API refuses, and the call reported "SkeletalMesh not found" for an asset
//   that exists. It now refuses by name before the editor asset API (alternatives: UModelingService.h).
//
// Safety contract of both tests:
// - Ownership: each test makes a new GUID folder, refuses to start if the folder, the mesh or its skeleton already
//   exists (asset registry or disk), creates its assets with bReplaceExisting = false and never saves; it deletes only
//   its two unsaved fixture objects (never the folder), and refuses if anything is on disk or unexpected.
// - Handles: a sentinel handle is created first; each service call is bracketed by a full before/after handle list.
//   Only the handle a call returned (or, as a reported error, a handle that appeared during that one call) is released.
//   The sentinel must survive unchanged and the final list must equal the starting one.
// - Gate (both tests): each runs only in an unattended editor started with -Vibe3DEmptyReadPIE (an isolated automation
//   host); anywhere else it logs "SKIPPED:" first and touches nothing. Deleting the fixture objects can clear the
//   editor's undo history, and the PIE test starts a play session.
// - PIE (PlayInEditor test only, NonNullRHI): it refuses to run if any play
//   session is active, queued or any PIE world context exists; starts its own single-process, single-client,
//   standalone, in-process session with a test-owned copy of the play settings. RequestPlaySession stores its own
//   duplicate of those settings (PlayLevel.cpp:1007-1019), and that duplicate becomes the session's
//   OriginalRequestParams.EditorPlaySettings (:1167); the test captures the duplicate from GetPlaySessionRequest() right
//   after its request and treats a session as ours only when the session info holds that same object; never cancels a queued request and never ends a session it has
//   not proven is ours; never saves. Any lost session or unreached assertion is an error.

static const EAutomationTestFlags kEmptyReadZeroFlags =
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter;
static const EAutomationTestFlags kEmptyReadPIEFlags =
	EAutomationTestFlags::EditorContext | EAutomationTestFlags::EngineFilter | EAutomationTestFlags::NonNullRHI;

namespace Vibe3DEmptyReadTests
{
	struct FOwnedFolder
	{
		FString Folder;
		FString Mesh;
		FString Skeleton;   // SaveMeshToSkeletalMesh with SkeletonPath "" creates <Mesh>_Skeleton
	};

	FOwnedFolder NewOwnedFolder(const TCHAR* MeshName)
	{
		FOwnedFolder F;
		F.Folder = FString::Printf(TEXT("/Game/Developers/Vibe3DEmptyReadTests_%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits));
		F.Mesh = F.Folder / MeshName;
		F.Skeleton = F.Mesh + TEXT("_Skeleton");
		return F;
	}

	FString DiskDir(const FString& LongPackagePath)
	{
		FString Out;
		return FPackageName::TryConvertLongPackageNameToFilename(LongPackagePath + TEXT("/"), Out) ? FPaths::ConvertRelativePathToFull(Out) : FString();
	}

	/** Preflight: nothing of ours may exist yet, in the asset registry or on disk. Returns the reason, empty when clear. */
	FString PreflightFolder(const FOwnedFolder& F)
	{
		if (UEditorAssetLibrary::DoesDirectoryExist(F.Folder)) { return TEXT("folder exists in the asset registry: ") + F.Folder; }
		const FString Disk = DiskDir(F.Folder);
		if (Disk.IsEmpty()) { return TEXT("folder has no disk mapping: ") + F.Folder; }
		if (IFileManager::Get().DirectoryExists(*Disk)) { return TEXT("folder exists on disk: ") + Disk; }
		for (const FString& P : { F.Mesh, F.Skeleton })
		{
			if (UEditorAssetLibrary::DoesAssetExist(P) || FPackageName::DoesPackageExist(P)) { return TEXT("asset already exists: ") + P; }
		}
		return FString();
	}

	/**
	 * Delete only our two fixture objects (mesh, skeleton), never the folder. Refuses (deletes nothing) when the folder has
	 * no disk mapping, anything of it is on disk, it holds any other asset or subfolder, or a registered fixture asset is
	 * not an unsaved in-memory object. The empty in-memory registry path is left; it never reaches disk.
	 */
	bool DeleteOwnedFixture(FAutomationTestBase& Test, const FOwnedFolder& F)
	{
		FAssetCompilingManager::Get().FinishAllCompilation();
		TArray<FString> Refuse;
		const FString Disk = DiskDir(F.Folder);
		if (Disk.IsEmpty()) { Refuse.Add(TEXT("no disk mapping")); }
		else if (IFileManager::Get().DirectoryExists(*Disk)) { Refuse.Add(TEXT("folder exists on disk: ") + Disk); }
		TSet<FString> Expected;
		TArray<UObject*> Objects;
		for (const FString& P : { F.Mesh, F.Skeleton })
		{
			const FString Name = FPackageName::GetLongPackageAssetName(P);
			Expected.Add(P + TEXT(".") + Name);
			if (FPackageName::DoesPackageExist(P)) { Refuse.Add(TEXT("saved to disk: ") + P); continue; }
			UPackage* Pkg = FindPackage(nullptr, *P);
			UObject* Obj = Pkg ? FindObject<UObject>(Pkg, *Name) : nullptr;
			if (Obj && !Pkg->GetLoadedPath().IsEmpty()) { Refuse.Add(TEXT("loaded from disk: ") + P); }
			else if (Obj) { Objects.Add(Obj); }
			else if (UEditorAssetLibrary::DoesAssetExist(P)) { Refuse.Add(TEXT("registered but not in memory: ") + P); }
		}
		for (const FString& Entry : UEditorAssetLibrary::ListAssets(F.Folder, /*bRecursive*/ true, /*bIncludeFolder*/ true))
		{
			if (!Expected.Contains(Entry)) { Refuse.Add(TEXT("unexpected content: ") + Entry); }
		}
		if (!Test.TestEqual(FString::Printf(TEXT("fixture deletion is safe (%s)"), *FString::Join(Refuse, TEXT("; "))), Refuse.Num(), 0))
		{
			return false;
		}
		bool bOk = Objects.Num() == 0 || Test.TestTrue(TEXT("exact fixture objects deleted"), UEditorAssetLibrary::DeleteLoadedAssets(Objects));
		for (const FString& P : { F.Mesh, F.Skeleton })
		{
			bOk &= Test.TestFalse(FString::Printf(TEXT("fixture gone: %s"), *P), UEditorAssetLibrary::DoesAssetExist(P));
			bOk &= Test.TestFalse(FString::Printf(TEXT("never saved: %s"), *P), FPackageName::DoesPackageExist(P));
		}
		bOk &= Test.TestFalse(TEXT("owned folder never reached disk"), IFileManager::Get().DirectoryExists(*Disk));
		bOk &= Test.TestEqual(TEXT("owned folder holds no assets"), UEditorAssetLibrary::ListAssets(F.Folder, true, false).Num(), 0);
		return bOk;
	}

	/** Packages dirty right now, transient and PIE copies excluded. */
	TSet<FString> DirtyPackages()
	{
		TSet<FString> Out;
		for (TObjectIterator<UPackage> It; It; ++It)
		{
			UPackage* P = *It;
			if (!P || !P->IsDirty() || P == GetTransientPackage() || P->HasAnyPackageFlags(PKG_PlayInEditor)) { continue; }
			const FString Name = P->GetName();
			if (Name.StartsWith(TEXT("/Temp/"))) { continue; }
			Out.Add(Name);
		}
		return Out;
	}

	/** New dirty packages outside our folder (the test must not dirty anything else). */
	TArray<FString> NewForeignDirty(const TSet<FString>& Before, const FOwnedFolder& F)
	{
		TArray<FString> Out;
		for (const FString& Name : DirtyPackages())
		{
			if (!Before.Contains(Name) && !Name.StartsWith(F.Folder + TEXT("/"))) { Out.Add(Name); }
		}
		return Out;
	}

	/** Handle bookkeeping: sentinel + full before/after lists; releases only what one call made. */
	struct FHandleLedger
	{
		TArray<int32> Start;
		int32 Sentinel = -1;
		int32 SentinelTris = -1;

		void Open(FAutomationTestBase& Test)
		{
			Sentinel = UModelingService::CreateMesh().Handle;
			UGeometryScriptLibrary_MeshPrimitiveFunctions::AppendBox(UModelingService::GetDynamicMesh(Sentinel), FGeometryScriptPrimitiveOptions(),
				FTransform::Identity, 10.f, 10.f, 10.f);
			SentinelTris = UModelingService::GetDynamicMesh(Sentinel)->GetTriangleCount();
			Test.TestTrue(TEXT("sentinel handle made"), Sentinel >= 0 && SentinelTris > 0);
			Start = UModelingService::ListMeshes();
			Start.Sort();
		}

		/** Run Call; check the handle list grew by exactly ExpectedNew (the returned handle); release only that call's handles. */
		FModelingResult Call(FAutomationTestBase& Test, const FString& What, int32 ExpectedNew, TFunctionRef<FModelingResult()> Fn)
		{
			TArray<int32> Before = UModelingService::ListMeshes();
			const FModelingResult R = Fn();
			TArray<int32> New;
			for (const int32 H : UModelingService::ListMeshes()) { if (!Before.Contains(H)) { New.Add(H); } }
			Test.TestEqual(FString::Printf(TEXT("%s: new session handles"), *What), New.Num(), ExpectedNew);
			if (ExpectedNew == 1 && New.Num() == 1) { Test.TestEqual(FString::Printf(TEXT("%s: the new handle is the returned one"), *What), New[0], R.Handle); }
			for (const int32 H : New) { UModelingService::ReleaseMesh(H); }   // only handles this one call created
			TArray<int32> After = UModelingService::ListMeshes();
			After.Sort(); Before.Sort();
			Test.TestTrue(FString::Printf(TEXT("%s: handle list restored"), *What), After == Before);
			return R;
		}

		void Close(FAutomationTestBase& Test)
		{
			UDynamicMesh* S = UModelingService::GetDynamicMesh(Sentinel);
			Test.TestTrue(TEXT("sentinel handle survived unchanged"), S != nullptr && S->GetTriangleCount() == SentinelTris);
			TArray<int32> End = UModelingService::ListMeshes();
			End.Sort();
			Test.TestTrue(TEXT("handle list at the end equals the start"), End == Start);
			Test.TestTrue(TEXT("sentinel released"), UModelingService::ReleaseMesh(Sentinel));
		}
	};

	/** A one-bone, fully weighted skeletal box, created unsaved through the service, never replacing anything. */
	bool MakeSkeletalBox(const FString& Path, FString& OutMessage)
	{
		const int32 H = UModelingService::CreateMesh().Handle;
		UGeometryScriptLibrary_MeshPrimitiveFunctions::AppendBox(UModelingService::GetDynamicMesh(H), FGeometryScriptPrimitiveOptions(),
			FTransform::Identity, 100.f, 100.f, 100.f, 2, 2, 2);
		FModelingBoneDef Root;
		Root.Name = TEXT("root");
		const bool bBones = UModelingService::CreateBones(H, { Root }).bSuccess;
		const bool bBound = UModelingService::BindSelectionToBone(H, TEXT(""), TEXT("root"), 1.f).bSuccess;
		const FModelingResult Saved = UModelingService::SaveMeshToSkeletalMesh(H, Path, TEXT(""), /*bReplaceExisting*/ false, /*bSaveAsset*/ false);
		UModelingService::ReleaseMesh(H);
		OutMessage = Saved.Message;
		return bBones && bBound && Saved.bSuccess;
	}

	/** The engine's own asset read of a LOD, independent of the service. */
	int32 NativeAssetVertexCount(USkeletalMesh* Mesh, int32 LODIndex, bool& bOutSuccess)
	{
		UDynamicMesh* Out = NewObject<UDynamicMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		FGeometryScriptMeshReadLOD Read;
		Read.LODIndex = LODIndex;
		EGeometryScriptOutcomePins Outcome = EGeometryScriptOutcomePins::Failure;
		UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshFromSkeletalMesh(Mesh, Out, FGeometryScriptCopyMeshFromAssetOptions(), Read, Outcome);
		bOutSuccess = Outcome == EGeometryScriptOutcomePins::Success;
		return Out->GetMeshRef().VertexCount();
	}

	/** The engine's own posed component read (the route the PIE refusal names for a posed component). */
	int32 NativeComponentVertexCount(USceneComponent* Component, bool& bOutSuccess)
	{
		UDynamicMesh* Out = NewObject<UDynamicMesh>(GetTransientPackage(), NAME_None, RF_Transient);
		FTransform LocalToWorld;
		EGeometryScriptOutcomePins Outcome = EGeometryScriptOutcomePins::Failure;
		UGeometryScriptLibrary_SceneUtilityFunctions::CopyMeshFromComponent(Component, Out, FGeometryScriptCopyMeshFromComponentOptions(), false, LocalToWorld, Outcome);
		bOutSuccess = Outcome == EGeometryScriptOutcomePins::Success;
		return Out->GetMeshRef().VertexCount();
	}

	/** The running session is ours only when the engine's session info holds our own settings object. */
	bool IsOurSession(const ULevelEditorPlaySettings* Ours)
	{
		const TOptional<FPlayInEditorSessionInfo> Info = GEditor ? GEditor->GetPlayInEditorSessionInfo() : TOptional<FPlayInEditorSessionInfo>();
		return Ours && Info.IsSet() && Info->OriginalRequestParams.EditorPlaySettings.Get() == Ours;
	}

	/** Any play session at all: running, queued, or a PIE world context left behind. */
	FString PlaySessionState()
	{
		if (!GEditor) { return TEXT("no GEditor"); }
		if (GEditor->PlayWorld) { return TEXT("a PIE world is running: ") + GEditor->PlayWorld->GetPathName(); }
		if (GEditor->IsPlaySessionInProgress()) { return GEditor->IsPlaySessionRequestQueued() ? TEXT("a play session is queued") : TEXT("a play session is in progress"); }
		if (GIsPlayInEditorWorld) { return TEXT("GIsPlayInEditorWorld is set"); }
		for (const FWorldContext& Context : GEngine->GetWorldContexts())
		{
			if (Context.WorldType == EWorldType::PIE) { return TEXT("a PIE world context exists"); }
		}
		return FString();
	}
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVibe3DSkeletalReadZeroVertexTest, "Vibe3D.Modeling.SkeletalReadEmpty.ZeroVertexLOD", kEmptyReadZeroFlags)
bool FVibe3DSkeletalReadZeroVertexTest::RunTest(const FString&)
{
	using namespace Vibe3DEmptyReadTests;
	if (!FApp::IsUnattended() || !FParse::Param(FCommandLine::Get(), TEXT("Vibe3DEmptyReadPIE")))
	{
		AddInfo(TEXT("SKIPPED: deletes its unsaved fixture objects (can clear the editor's undo history); runs only in an unattended isolated automation editor with -Vibe3DEmptyReadPIE"));
		return true;
	}
	const FOwnedFolder F = NewOwnedFolder(TEXT("SK_EmptyRead"));
	const FString Pre = PreflightFolder(F);
	if (!Pre.IsEmpty()) { AddError(TEXT("preflight: ") + Pre); return false; }   // nothing created, nothing to clean
	const TSet<FString> DirtyBefore = DirtyPackages();
	FHandleLedger Ledger;
	Ledger.Open(*this);

	FString Made;
	const bool bMade = MakeSkeletalBox(F.Mesh, Made);
	USkeletalMesh* Mesh = bMade ? LoadObject<USkeletalMesh>(nullptr, *F.Mesh) : nullptr;
	if (!TestTrue(FString::Printf(TEXT("fixture made: %s"), *Made), bMade && Mesh != nullptr))
	{
		if (UEditorAssetLibrary::DoesDirectoryExist(F.Folder)) { DeleteOwnedFixture(*this, F); }
		Ledger.Close(*this);
		return false;
	}

	bool bNative0 = false;
	const int32 LOD0Verts = NativeAssetVertexCount(Mesh, 0, bNative0);
	TestTrue(TEXT("engine: native LOD 0 read has vertices"), bNative0 && LOD0Verts > 0);

	// Fixture: an empty mesh written as LOD 1 with the engine's own writer (a natural asset state, not a test seam).
	UDynamicMesh* Empty = NewObject<UDynamicMesh>(GetTransientPackage(), NAME_None, RF_Transient);
	FGeometryScriptMeshWriteLOD Write;
	Write.LODIndex = 1;
	EGeometryScriptOutcomePins WriteOutcome = EGeometryScriptOutcomePins::Failure;
	UGeometryScriptLibrary_StaticMeshFunctions::CopyMeshToSkeletalMesh(Empty, Mesh, FGeometryScriptCopyMeshToAssetOptions(), Write, WriteOutcome);
	FAssetCompilingManager::Get().FinishAllCompilation();
	bool bNative1 = false;
	const int32 LOD1Verts = NativeAssetVertexCount(Mesh, 1, bNative1);
	const bool bSourceModel = Mesh->HasMeshDescription(1);
	AddInfo(FString::Printf(TEXT("fixture: write outcome %d, LODs %d, LOD 1 source model %d, native LOD 1 success %d with %d vertices"),
		static_cast<int32>(WriteOutcome), Mesh->GetLODNum(), bSourceModel ? 1 : 0, bNative1 ? 1 : 0, LOD1Verts));
	const bool bReached = TestTrue(TEXT("engine: native read of the empty source-model LOD succeeds with 0 vertices"),
		WriteOutcome == EGeometryScriptOutcomePins::Success && bNative1 && LOD1Verts == 0 && Mesh->GetLODNum() == 2 && bSourceModel);

	if (bReached)
	{
		const FModelingResult Empty1 = Ledger.Call(*this, TEXT("zero-vertex load"), 0, [&] { return UModelingService::LoadMeshFromSkeletalMesh(F.Mesh, 1); });
		AddInfo(Empty1.Message);
		TestFalse(TEXT("zero-vertex LOD is not reported as a successful load"), Empty1.bSuccess);
		TestEqual(TEXT("no handle returned for the zero-vertex LOD"), Empty1.Handle, -1);
		TestTrue(TEXT("message names the asset and LOD"), Empty1.Message.Contains(F.Mesh + TEXT(" LOD 1 ")));
		TestTrue(TEXT("message says the LOD has 0 vertices"), Empty1.Message.Contains(TEXT("has 0 vertices")));
		TestTrue(TEXT("message names the source model and the editor world"), Empty1.Message.Contains(TEXT("(source model, read in the editor world)")));

		// RemapLODBones walks every LOD and reports an empty one as untouched; the refusal must not abort it.
		// Reference = the mesh itself: nothing is re-weighted, nothing is written (bSaveAsset false).
		const FModelingResult Remap = Ledger.Call(*this, TEXT("RemapLODBones"), 0, [&] { return UModelingService::RemapLODBones(F.Mesh, F.Mesh, false); });
		TestTrue(FString::Printf(TEXT("control: RemapLODBones still walks the empty LOD: %s"), *Remap.Message),
			Remap.bSuccess && Remap.Message.Contains(TEXT("LOD 1: nothing weighted")) && Remap.VertexCount == 0);
	}
	else
	{
		AddError(TEXT("not run: the zero-vertex service checks (fixture did not produce an empty source-model LOD)"));
	}

	// Control: the populated LOD of the same asset still loads, with the engine's count, into exactly one handle.
	const FModelingResult Loaded0 = Ledger.Call(*this, TEXT("LOD 0 load"), 1, [&] { return UModelingService::LoadMeshFromSkeletalMesh(F.Mesh, 0); });
	TestTrue(FString::Printf(TEXT("control: LOD 0 loads: %s"), *Loaded0.Message), Loaded0.bSuccess && Loaded0.Handle >= 0);
	TestEqual(TEXT("control: LOD 0 vertex count equals the native read"), Loaded0.VertexCount, LOD0Verts);

	const TArray<FString> Foreign = NewForeignDirty(DirtyBefore, F);
	TestEqual(FString::Printf(TEXT("no package outside the owned folder was dirtied (%s)"), *FString::Join(Foreign, TEXT(", "))), Foreign.Num(), 0);
	DeleteOwnedFixture(*this, F);
	Ledger.Close(*this);
	return true;
}

IMPLEMENT_SIMPLE_AUTOMATION_TEST(FVibe3DSkeletalReadPIETest, "Vibe3D.Modeling.SkeletalReadEmpty.PlayInEditor", kEmptyReadPIEFlags)
bool FVibe3DSkeletalReadPIETest::RunTest(const FString&)
{
	using namespace Vibe3DEmptyReadTests;
	if (!FApp::IsUnattended() || !FParse::Param(FCommandLine::Get(), TEXT("Vibe3DEmptyReadPIE")))
	{
		AddInfo(TEXT("SKIPPED: starts its own PIE session; runs only in an unattended isolated automation editor with -Vibe3DEmptyReadPIE"));
		return true;
	}
	const FString Busy = PlaySessionState();
	if (!Busy.IsEmpty()) { AddError(TEXT("refusing to run, not our session: ") + Busy); return false; }   // touches nothing

	struct FState
	{
		FOwnedFolder F;
		TSet<FString> DirtyBefore;
		FHandleLedger Ledger;
		int32 EditorVerts = -1;
		double Start = 0.0;
		TWeakObjectPtr<UWorld> OurWorld;
		bool bRequested = false;
		bool bPIEChecked = false;
		TWeakObjectPtr<const ULevelEditorPlaySettings> OurSettings;   // the engine's queued duplicate, not our pre-request object
		bool bSkipPIE = false;
		FString ActorName;
		int32 TicksWaited = 0;
	};
	TSharedRef<FState> S = MakeShared<FState>();
	S->F = NewOwnedFolder(TEXT("SK_PIERead"));
	const FString Pre = PreflightFolder(S->F);
	if (!Pre.IsEmpty()) { AddError(TEXT("preflight: ") + Pre); return false; }
	S->DirtyBefore = DirtyPackages();
	S->Ledger.Open(*this);

	FString Made;
	const bool bMade = MakeSkeletalBox(S->F.Mesh, Made);
	USkeletalMesh* Mesh = bMade ? LoadObject<USkeletalMesh>(nullptr, *S->F.Mesh) : nullptr;
	if (!TestTrue(FString::Printf(TEXT("fixture made: %s"), *Made), bMade && Mesh != nullptr))
	{
		if (UEditorAssetLibrary::DoesDirectoryExist(S->F.Folder)) { DeleteOwnedFixture(*this, S->F); }
		S->Ledger.Close(*this);
		return false;
	}
	bool bNative = false;
	S->EditorVerts = NativeAssetVertexCount(Mesh, 0, bNative);
	TestTrue(TEXT("engine: native editor-world read has vertices"), bNative && S->EditorVerts > 0);
	const FModelingResult EditorLoad = S->Ledger.Call(*this, TEXT("editor-world load"), 1, [&] { return UModelingService::LoadMeshFromSkeletalMesh(S->F.Mesh, 0); });
	TestTrue(TEXT("control: editor-world load succeeds with the native count"), EditorLoad.bSuccess && EditorLoad.VertexCount == S->EditorVerts);

	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, S]()
	{
		const FString Again = PlaySessionState();
		if (!Again.IsEmpty()) { AddError(TEXT("a play session appeared before ours, not starting: ") + Again); S->bSkipPIE = true; return true; }
		// Our own session: a test-owned copy of the play settings, single process, one client, standalone, in-process.
		// The engine duplicates it on request; only the queued duplicate identifies our session (see the header comment).
		ULevelEditorPlaySettings* Settings = DuplicateObject<ULevelEditorPlaySettings>(GetDefault<ULevelEditorPlaySettings>(), GetTransientPackage());
		Settings->SetPlayNetMode(EPlayNetMode::PIE_Standalone);
		Settings->SetRunUnderOneProcess(true);
		Settings->SetPlayNumberOfClients(1);
		Settings->bLaunchSeparateServer = false;
		FRequestPlaySessionParams Params;
		Params.WorldType = EPlaySessionWorldType::PlayInEditor;
		Params.SessionDestination = EPlaySessionDestinationType::InProcess;
		Params.EditorPlaySettings = Settings;
		GEditor->RequestPlaySession(Params);
		S->bRequested = true;
		// Capture the engine's queued duplicate in the same frame (nothing else can queue in between). It must exist,
		// differ from our pre-request object, and carry our settings; otherwise we cannot identify the session.
		const TOptional<FRequestPlaySessionParams> Queued = GEditor->GetPlaySessionRequest();
		const ULevelEditorPlaySettings* QueuedSettings = Queued.IsSet() ? Queued->EditorPlaySettings.Get() : nullptr;
		EPlayNetMode QueuedNetMode = PIE_Client;
		bool bQueuedOneProcess = false;
		int32 QueuedClients = 0;
		const bool bCarriesOurs = QueuedSettings
			&& QueuedSettings->GetPlayNetMode(QueuedNetMode) && QueuedNetMode == PIE_Standalone
			&& QueuedSettings->GetRunUnderOneProcess(bQueuedOneProcess) && bQueuedOneProcess
			&& QueuedSettings->GetPlayNumberOfClients(QueuedClients) && QueuedClients == 1
			&& !QueuedSettings->bLaunchSeparateServer
			&& Queued->WorldType == EPlaySessionWorldType::PlayInEditor && Queued->SessionDestination == EPlaySessionDestinationType::InProcess;
		if (!QueuedSettings || QueuedSettings == Settings || !bCarriesOurs)
		{
			// Without the duplicate we cannot prove which session is ours: leave everything as is (no cancel, no end).
			AddError(TEXT("our play request was not queued as expected (no engine duplicate of our settings); not proven ours, PIE part not run"));
			S->bSkipPIE = true;
			return true;
		}
		S->OurSettings = QueuedSettings;
		S->Start = FPlatformTime::Seconds();
		return true;
	}));
	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, S]()
	{
		if (S->bSkipPIE) { return true; }
		if (GEditor->PlayWorld && !GEditor->IsPlaySessionRequestQueued())
		{
			if (!IsOurSession(S->OurSettings.Get()))
			{
				AddError(TEXT("a PIE session started that is not proven ours; not touching it: ") + GEditor->PlayWorld->GetPathName());
				S->bSkipPIE = true;
				return true;
			}
			S->OurWorld = GEditor->PlayWorld;
			int32 PIEContexts = 0;
			for (const FWorldContext& Context : GEngine->GetWorldContexts()) { PIEContexts += Context.WorldType == EWorldType::PIE ? 1 : 0; }
			TestEqual(TEXT("exactly one PIE world (single client, no server)"), PIEContexts, 1);
			return true;
		}
		if (FPlatformTime::Seconds() - S->Start > 60.0) { AddError(TEXT("our PIE session did not start within 60 s (any queued request is left as is)")); S->bSkipPIE = true; return true; }
		return false;
	}));
	// Spawn a posed skinned actor in our PIE world for the skinned-component route and the native component read.
	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, S]()
	{
		if (S->bSkipPIE) { return true; }
		if (!S->OurWorld.IsValid() || GEditor->PlayWorld != S->OurWorld.Get()) { AddError(TEXT("our PIE session was lost before the actor spawn")); S->bSkipPIE = true; return true; }
		FActorSpawnParameters Spawn;
		S->ActorName = FString::Printf(TEXT("Vibe3DEmptyReadActor_%s"), *FGuid::NewGuid().ToString(EGuidFormats::Digits));
		Spawn.Name = FName(*S->ActorName);
		Spawn.NameMode = FActorSpawnParameters::ESpawnActorNameMode::Required_ErrorAndReturnNull;
		ASkeletalMeshActor* Actor = S->OurWorld->SpawnActor<ASkeletalMeshActor>(FVector::ZeroVector, FRotator::ZeroRotator, Spawn);
		if (!TestNotNull(TEXT("PIE actor spawned"), Actor)) { return true; }
		Actor->GetSkeletalMeshComponent()->SetSkeletalMeshAsset(LoadObject<USkeletalMesh>(nullptr, *S->F.Mesh));
		return true;
	}));
	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, S]()
	{
		if (S->bSkipPIE) { return true; }
		if (!S->OurWorld.IsValid() || GEditor->PlayWorld != S->OurWorld.Get()) { AddError(TEXT("our PIE session was lost before the PIE assertions")); S->bSkipPIE = true; return true; }
		ASkeletalMeshActor* Actor = FindObject<ASkeletalMeshActor>(S->OurWorld->PersistentLevel, *S->ActorName);
		USkeletalMeshComponent* Component = Actor ? Actor->GetSkeletalMeshComponent() : nullptr;
		if (Component && Component->GetNumComponentSpaceTransforms() == 0 && ++S->TicksWaited < 120) { return false; }   // let it tick a pose
		const FString PlayWorldPath = S->OurWorld->GetPathName();

		// Engine: both native routes work during PIE and agree with the editor count; unchanged by the fix.
		bool bAsset = false;
		const int32 AssetVerts = NativeAssetVertexCount(LoadObject<USkeletalMesh>(nullptr, *S->F.Mesh), 0, bAsset);
		TestTrue(TEXT("engine: native asset read during PIE returns the editor count"), bAsset && AssetVerts == S->EditorVerts);
		bool bComponent = false;
		const int32 ComponentVerts = Component ? NativeComponentVertexCount(Component, bComponent) : -1;
		TestTrue(TEXT("engine: native posed component read during PIE returns the editor count"), bComponent && ComponentVerts == S->EditorVerts);

		const FModelingResult R = S->Ledger.Call(*this, TEXT("PIE load"), 0, [&] { return UModelingService::LoadMeshFromSkeletalMesh(S->F.Mesh, 0); });
		AddInfo(R.Message);
		TestFalse(TEXT("the load is refused during PIE"), R.bSuccess);
		TestEqual(TEXT("no handle returned during PIE"), R.Handle, -1);
		TestTrue(TEXT("refusal names Play In Editor and the full play-world path"),
			R.Message.Contains(TEXT("while Play In Editor runs")) && R.Message.Contains(TEXT("(play world ") + PlayWorldPath + TEXT(")")));
		TestTrue(TEXT("refusal names the asset and LOD"), R.Message.Contains(S->F.Mesh + TEXT(" LOD 0 ")));
		TestTrue(TEXT("refusal names both native reads"),
			R.Message.Contains(TEXT("unreal.GeometryScript_AssetUtils.copy_mesh_from_skeletal_mesh"))
			&& R.Message.Contains(TEXT("unreal.GeometryScript_SceneUtils.copy_mesh_from_component")));
		TestFalse(TEXT("an existing asset is not reported as not found"), R.Message.Contains(TEXT("not found")));

		// Skinned-component route (upstream #5): finds our PIE actor, then reaches the same refusal (not "not found",
		// not the no-pose refusal that comes before the load).
		TestTrue(TEXT("setup: PIE component has an evaluated pose"), Component && Component->GetNumComponentSpaceTransforms() > 0);
		const FModelingResult K = S->Ledger.Call(*this, TEXT("PIE skinned-component load"), 0,
			[&] { return UModelingService::LoadMeshFromSkinnedComponent(S->ActorName, TEXT(""), false, 0, true); });
		AddInfo(K.Message);
		TestTrue(TEXT("skinned-component route refuses with the PIE message"),
			!K.bSuccess && K.Message.Contains(TEXT("while Play In Editor runs")) && K.Message.Contains(PlayWorldPath)
			&& K.Message.Contains(TEXT("copy_mesh_from_component")) && !K.Message.Contains(TEXT("not found")));
		// The editor asset API's own refusal ("The Editor is currently in a play mode.") is an error log line, which this
		// test reports as an error: both routes must refuse before reaching it.
		if (Actor) { Actor->Destroy(); }
		S->bPIEChecked = true;
		return true;
	}));
	// End only the session we started, identified by its world.
	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, S]()
	{
		if (!S->bRequested) { return true; }
		if (GEditor->PlayWorld && GEditor->PlayWorld == S->OurWorld.Get() && IsOurSession(S->OurSettings.Get())) { GEditor->RequestEndPlayMap(); }
		else if (GEditor->PlayWorld) { AddError(TEXT("the running PIE world is not proven ours; not ending it: ") + GEditor->PlayWorld->GetPathName()); }
		else if (GEditor->IsPlaySessionRequestQueued()) { AddError(TEXT("a play session request is still queued; not cancelling it")); }
		S->Start = FPlatformTime::Seconds();
		return true;
	}));
	ADD_LATENT_AUTOMATION_COMMAND(FFunctionLatentCommand([this, S]()
	{
		const bool bOursRunning = S->OurWorld.IsValid() && GEditor->PlayWorld == S->OurWorld.Get();
		if (bOursRunning && FPlatformTime::Seconds() - S->Start < 60.0) { return false; }
		TestFalse(TEXT("our PIE session ended"), bOursRunning);
		if (!S->bPIEChecked) { AddError(TEXT("the PIE assertions did not run")); }
		const bool bSafe = !GEditor->PlayWorld && !GEditor->IsPlaySessionInProgress();
		if (bSafe)
		{
			const FModelingResult After = S->Ledger.Call(*this, TEXT("editor-world load after PIE"), 1, [&] { return UModelingService::LoadMeshFromSkeletalMesh(S->F.Mesh, 0); });
			TestTrue(FString::Printf(TEXT("control: editor-world load works again after PIE: %s"), *After.Message), After.bSuccess && After.VertexCount == S->EditorVerts);
		}
		const TArray<FString> Foreign = NewForeignDirty(S->DirtyBefore, S->F);
		TestEqual(FString::Printf(TEXT("no package outside the owned folder was dirtied (%s)"), *FString::Join(Foreign, TEXT(", "))), Foreign.Num(), 0);
		if (bSafe) { DeleteOwnedFixture(*this, S->F); }
		else { AddError(TEXT("a play session still runs or is queued; cleanup skipped, fixture left in memory: ") + S->F.Folder); }
		S->Ledger.Close(*this);
		return true;
	}));
	return true;
}

#endif // WITH_AUTOMATION_TESTS
