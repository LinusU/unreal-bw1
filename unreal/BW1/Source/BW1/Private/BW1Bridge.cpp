#include "BW1Bridge.h"

#include "HAL/PlatformProcess.h"
#include "InputCoreTypes.h"

FBW1Bridge::~FBW1Bridge()
{
	if (Handle && StopFn)
	{
		StopFn(Handle);
	}
	if (Library)
	{
		FPlatformProcess::FreeDllHandle(Library);
	}
}

TUniquePtr<FBW1Bridge> FBW1Bridge::Start(const FString& LibraryPath, const FString& ConfigJson, FString& OutError)
{
	TUniquePtr<FBW1Bridge> B(new FBW1Bridge());
	B->Library = FPlatformProcess::GetDllHandle(*LibraryPath);
	if (!B->Library)
	{
		OutError = FString::Printf(TEXT("Could not load the bridge library %s (build it with `cargo build --release -p bw1-bridge`)"), *LibraryPath);
		return nullptr;
	}

	bool bOk = true;
	auto Resolve = [&B, &bOk, &OutError](auto& Fn, const TCHAR* Name)
	{
		Fn = reinterpret_cast<std::remove_reference_t<decltype(Fn)>>(FPlatformProcess::GetDllExport(B->Library, Name));
		if (!Fn)
		{
			bOk = false;
			OutError = FString::Printf(TEXT("Bridge library has no %s"), Name);
		}
	};
	Resolve(B->StartFn, TEXT("bw1_start"));
	Resolve(B->StopFn, TEXT("bw1_stop"));
	Resolve(B->LastErrorFn, TEXT("bw1_last_error"));
	Resolve(B->PollFn, TEXT("bw1_poll"));
	Resolve(B->EntitiesFn, TEXT("bw1_entities"));
	Resolve(B->MistsFn, TEXT("bw1_mists"));
	Resolve(B->HandVerticesFn, TEXT("bw1_hand_vertices"));
	Resolve(B->HandIndicesFn, TEXT("bw1_hand_indices"));
	Resolve(B->PosedFn, TEXT("bw1_posed"));
	Resolve(B->HudFn, TEXT("bw1_hud"));
	Resolve(B->MouseMoveFn, TEXT("bw1_mouse_move"));
	Resolve(B->MouseButtonFn, TEXT("bw1_mouse_button"));
	Resolve(B->WheelFn, TEXT("bw1_wheel"));
	Resolve(B->KeyFn, TEXT("bw1_key"));
	Resolve(B->CameraDriveFn, TEXT("bw1_camera_drive"));
	Resolve(B->CameraReleaseFn, TEXT("bw1_camera_release"));
	Resolve(B->CursorFollowedFn, TEXT("bw1_cursor_followed"));
	Resolve(B->SetOriginalFn, TEXT("bw1_set_original"));
	Resolve(B->FrameFn, TEXT("bw1_frame"));
	Resolve(B->SetHoldFn, TEXT("bw1_set_hold"));
	Resolve(B->HeldFn, TEXT("bw1_held"));
	Resolve(B->CheckpointFn, TEXT("bw1_checkpoint"));
	Resolve(B->CheckpointStateFn, TEXT("bw1_checkpoint_state"));
	if (!bOk)
	{
		return nullptr;
	}

	B->Handle = B->StartFn(TCHAR_TO_UTF8(*ConfigJson));
	if (!B->Handle)
	{
		OutError = B->GetError();
		return nullptr;
	}
	return B;
}

EBW1Poll FBW1Bridge::Poll(FBW1StatusRaw& OutStatus, TConstArrayView<FBW1EntityRaw>& OutEntities, TConstArrayView<FBW1MistRaw>& OutMists)
{
	FMemory::Memzero(OutStatus);
	const int32 Result = PollFn(Handle, &OutStatus);
	if (Result != 1)
	{
		OutEntities = {};
		OutMists = {};
		return Result == 2 ? EBW1Poll::Exited : EBW1Poll::Failed;
	}
	OutEntities = TConstArrayView<FBW1EntityRaw>(EntitiesFn(Handle), OutStatus.EntityCount);
	OutMists = TConstArrayView<FBW1MistRaw>(MistsFn(Handle), OutStatus.MistCount);
	return EBW1Poll::Running;
}

void FBW1Bridge::Hand(const FBW1StatusRaw& Status, TConstArrayView<FBW1HandVertexRaw>& OutVertices, TConstArrayView<uint32>& OutIndices) const
{
	OutVertices = TConstArrayView<FBW1HandVertexRaw>(HandVerticesFn(Handle), Status.HandVertexCount);
	OutIndices = TConstArrayView<uint32>(HandIndicesFn(Handle), Status.HandIndexCount);
}

void FBW1Bridge::Hud(FBW1HudRaw& Out) const
{
	FMemory::Memzero(Out);
	HudFn(Handle, &Out);
}

void FBW1Bridge::Posed(const FBW1StatusRaw& Status, TArray<FBW1PosedRaw>& Out) const
{
	Out.SetNumUninitialized(Status.PosedCount);
	for (uint32 i = 0; i < Status.PosedCount; ++i)
	{
		if (!PosedFn(Handle, i, &Out[i]))
		{
			Out.SetNum(i);
			break;
		}
	}
}

FString FBW1Bridge::GetError() const
{
	const char* E = LastErrorFn ? LastErrorFn() : nullptr;
	return E ? FString(UTF8_TO_TCHAR(E)) : FString();
}

void FBW1Bridge::MouseMove(float U, float V, float Aspect) { MouseMoveFn(Handle, U, V, Aspect); }
void FBW1Bridge::MouseButton(uint32 Button, bool bDown) { MouseButtonFn(Handle, Button, bDown ? 1 : 0); }
void FBW1Bridge::Wheel(int32 Delta) { WheelFn(Handle, Delta); }
void FBW1Bridge::Key(uint32 VirtualKey, bool bDown) { KeyFn(Handle, VirtualKey, bDown ? 1 : 0); }

void FBW1Bridge::CameraDrive(const FVector& Eye, const FVector& Focus, uint32 Sample)
{
	const FVector3f E(Eye), F(Focus);
	const float EyeRaw[3] = { E.X, E.Y, E.Z }, FocusRaw[3] = { F.X, F.Y, F.Z };
	CameraDriveFn(Handle, EyeRaw, FocusRaw, Sample);
}

void FBW1Bridge::CameraRelease() { CameraReleaseFn(Handle); }
void FBW1Bridge::CursorFollowed(uint64 Sets) { CursorFollowedFn(Handle, Sets); }

uint32 BW1VirtualKeyFor(const FKey& Key)
{
	static const TMap<FKey, uint32> Table = []
	{
		TMap<FKey, uint32> T;
		const FKey Letters[] = { EKeys::A, EKeys::B, EKeys::C, EKeys::D, EKeys::E, EKeys::F, EKeys::G, EKeys::H, EKeys::I,
			EKeys::J, EKeys::K, EKeys::L, EKeys::M, EKeys::N, EKeys::O, EKeys::P, EKeys::Q, EKeys::R, EKeys::S, EKeys::T,
			EKeys::U, EKeys::V, EKeys::W, EKeys::X, EKeys::Y, EKeys::Z };
		for (int32 i = 0; i < 26; ++i) { T.Add(Letters[i], 0x41 + i); }
		const FKey Digits[] = { EKeys::Zero, EKeys::One, EKeys::Two, EKeys::Three, EKeys::Four, EKeys::Five, EKeys::Six,
			EKeys::Seven, EKeys::Eight, EKeys::Nine };
		for (int32 i = 0; i < 10; ++i) { T.Add(Digits[i], 0x30 + i); }
		const FKey Numpad[] = { EKeys::NumPadZero, EKeys::NumPadOne, EKeys::NumPadTwo, EKeys::NumPadThree, EKeys::NumPadFour,
			EKeys::NumPadFive, EKeys::NumPadSix, EKeys::NumPadSeven, EKeys::NumPadEight, EKeys::NumPadNine };
		for (int32 i = 0; i < 10; ++i) { T.Add(Numpad[i], 0x60 + i); }
		const FKey Fn[] = { EKeys::F1, EKeys::F2, EKeys::F3, EKeys::F4, EKeys::F5, EKeys::F6, EKeys::F7, EKeys::F8,
			EKeys::F9, EKeys::F10, EKeys::F11 };
		for (int32 i = 0; i < 11; ++i) { T.Add(Fn[i], 0x70 + i); }
		T.Add(EKeys::Escape, 0x1B);
		T.Add(EKeys::Enter, 0x0D);
		T.Add(EKeys::SpaceBar, 0x20);
		T.Add(EKeys::Tab, 0x09);
		T.Add(EKeys::BackSpace, 0x08);
		T.Add(EKeys::LeftShift, 0xA0);
		T.Add(EKeys::RightShift, 0xA1);
		T.Add(EKeys::LeftControl, 0xA2);
		T.Add(EKeys::RightControl, 0xA3);
		T.Add(EKeys::LeftAlt, 0xA4);
		T.Add(EKeys::RightAlt, 0xA5);
		// The Mac command key stands in for Ctrl, which B&W uses for camera rotation.
		T.Add(EKeys::LeftCommand, 0xA2);
		T.Add(EKeys::RightCommand, 0xA3);
		T.Add(EKeys::Left, 0x25);
		T.Add(EKeys::Up, 0x26);
		T.Add(EKeys::Right, 0x27);
		T.Add(EKeys::Down, 0x28);
		T.Add(EKeys::Home, 0x24);
		T.Add(EKeys::End, 0x23);
		T.Add(EKeys::PageUp, 0x21);
		T.Add(EKeys::PageDown, 0x22);
		T.Add(EKeys::Insert, 0x2D);
		T.Add(EKeys::Delete, 0x2E);
		T.Add(EKeys::Equals, 0xBB);
		T.Add(EKeys::Hyphen, 0xBD);
		T.Add(EKeys::Comma, 0xBC);
		T.Add(EKeys::Period, 0xBE);
		return T;
	}();
	const uint32* Vk = Table.Find(Key);
	return Vk ? *Vk : 0;
}

void FBW1Bridge::SetOriginal(bool bOn)
{
	SetOriginalFn(Handle, bOn ? 1 : 0);
}

void FBW1Bridge::SetHold(bool bOn)
{
	SetHoldFn(Handle, bOn ? 1 : 0);
}

bool FBW1Bridge::IsHeld() const
{
	return HeldFn(Handle) != 0;
}

void FBW1Bridge::Checkpoint(const FString& Path)
{
	CheckpointFn(Handle, TCHAR_TO_UTF8(*Path));
}

int32 FBW1Bridge::CheckpointState(FString& OutError) const
{
	const int32 State = CheckpointStateFn(Handle);
	if (State < 0)
	{
		OutError = GetError();
	}
	return State;
}

const uint8* FBW1Bridge::Frame(uint32& OutWidth, uint32& OutHeight, uint64& OutSerial)
{
	return FrameFn(Handle, &OutWidth, &OutHeight, &OutSerial);
}
