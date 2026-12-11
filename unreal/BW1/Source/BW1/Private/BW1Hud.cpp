#include "BW1Hud.h"
#include "Engine/Canvas.h"
#include "Engine/Engine.h"
#include "Engine/Font.h"
#include "Engine/Texture2D.h"
#include "CanvasItem.h"
#include "Fonts/FontMeasure.h"
#include "Framework/Application/SlateApplication.h"
#include "Misc/FileHelper.h"
#include "Rendering/SlateRenderer.h"
#include "Styling/CoreStyle.h"

namespace
{
	/** The game lays everything out on an 800x600 screen. */
	constexpr double GameWidth = 800.0;
	/** The cinematic picture is 16:9 within it. */
	constexpr double WideAspect = 0.5625;
	/** Prompt flags: at the hand, and with four arrows round the picture. */
	constexpr uint32 AtHand = 0x02;
	constexpr uint32 Arrows = 0xF00;
	/** Ours: a prompt for a key (its text is the key's name) rather than a mouse button. */
	constexpr uint32 KeyCap = 0x10000;
	/** Prompt text height, and the clearance the game keeps round the picture. */
	constexpr double PromptText = 16.0;

	/** A 256x256 picture from the game's headerless RGB file and its 8-bit alpha file. */
	UTexture2D* LoadRaw(const FString& Rgb, const FString& Alpha)
	{
		constexpr int32 Size = 256;
		TArray<uint8> Colors, Alphas;
		if (!FFileHelper::LoadFileToArray(Colors, *Rgb) || !FFileHelper::LoadFileToArray(Alphas, *Alpha)
			|| Colors.Num() != Size * Size * 3 || Alphas.Num() != Size * Size)
		{
			UE_LOG(LogTemp, Warning, TEXT("BW1: cannot read the picture %s"), *Rgb);
			return nullptr;
		}
		UTexture2D* Texture = UTexture2D::CreateTransient(Size, Size, PF_B8G8R8A8);
		if (!Texture)
		{
			return nullptr;
		}
		Texture->SRGB = true;
		Texture->Filter = TF_Bilinear;
		Texture->AddressX = TA_Clamp;
		Texture->AddressY = TA_Clamp;
		uint8* Out = static_cast<uint8*>(Texture->GetPlatformData()->Mips[0].BulkData.Lock(LOCK_READ_WRITE));
		for (int32 i = 0; i < Size * Size; ++i)
		{
			Out[i * 4 + 0] = Colors[i * 3 + 2];
			Out[i * 4 + 1] = Colors[i * 3 + 1];
			Out[i * 4 + 2] = Colors[i * 3 + 0];
			Out[i * 4 + 3] = Alphas[i];
		}
		Texture->GetPlatformData()->Mips[0].BulkData.Unlock();
		Texture->UpdateResource();
		return Texture;
	}

	FLinearColor Argb(uint32 C, float Alpha = -1.f)
	{
		FColor Color((C >> 16) & 0xFF, (C >> 8) & 0xFF, C & 0xFF, C >> 24);
		FLinearColor Linear(Color);
		if (Alpha >= 0.f)
		{
			Linear.A = Alpha;
		}
		return Linear;
	}

	/** Our font, sized so its tallest letters are Height canvas units. */
	FSlateFontInfo Font(double Height)
	{
		static double PerPoint = 0.0;
		if (PerPoint <= 0.0)
		{
			PerPoint = 96.0 / 72.0;
			if (FSlateApplication::IsInitialized())
			{
				const TSharedRef<FSlateFontMeasure> Measure = FSlateApplication::Get().GetRenderer()->GetFontMeasureService();
				const double Tall = Measure->GetMaxCharacterHeight(FCoreStyle::GetDefaultFontStyle("Bold", 100));
				PerPoint = Tall > 0.0 ? Tall / 100.0 : PerPoint;
			}
		}
		return FCoreStyle::GetDefaultFontStyle("Bold", FMath::Max(1, FMath::RoundToInt32(Height / PerPoint)));
	}

	double Width(const FString& Text, const FSlateFontInfo& FontInfo)
	{
		if (FSlateApplication::IsInitialized())
		{
			return FSlateApplication::Get().GetRenderer()->GetFontMeasureService()->Measure(Text, FontInfo).X;
		}
		return Text.Len() * FontInfo.Size * 0.6;
	}

	/** Text the way the game draws it: over two black copies, up-left and down-right. */
	void Text(UCanvas* Canvas, const FString& String, const FSlateFontInfo& FontInfo, FVector2D At, FLinearColor Color, double Shadow)
	{
		FCanvasTextItem Item(At, FText::FromString(String), FontInfo, FLinearColor(0, 0, 0, Color.A));
		// Draws nothing without a font of the runtime kind, though FontInfo decides the look.
		Item.Font = GEngine->GetMediumFont();
		Item.BlendMode = SE_BLEND_Translucent;
		Item.Position = At - FVector2D(Shadow);
		Canvas->DrawItem(Item);
		Item.Position = At + FVector2D(Shadow);
		Canvas->DrawItem(Item);
		Item.SetColor(Color);
		Item.Position = At;
		Canvas->DrawItem(Item);
	}

	void Tile(UCanvas* Canvas, UTexture2D* Texture, FVector2D At, FVector2D Size, FVector2D UV0, FVector2D UV1, FLinearColor Color)
	{
		if (!Texture)
		{
			return;
		}
		FCanvasTileItem Item(At, Texture->GetResource(), Size, UV0, UV1, Color);
		Item.BlendMode = SE_BLEND_Translucent;
		Canvas->DrawItem(Item);
	}
}

void FBW1Hud::Load(const FString& GameRoot, TArray<TObjectPtr<UTexture2D>>& Keep)
{
	const FString Dir = GameRoot / TEXT("Data/Textures");
	Mouse = LoadRaw(Dir / TEXT("mousehelp.raw"), Dir / TEXT("mousehelpa.raw"));
	Atmos = LoadRaw(Dir / TEXT("ATMOS.RAW"), Dir / TEXT("ATMOSA.RAW"));
	Keep.Add(Mouse);
	Keep.Add(Atmos);
}

namespace
{
	/** How long a ball of fire's tail is, in seconds of its flight, and how many steps are kept. */
	constexpr double TailSeconds = 1.4;
	constexpr int32 MaxSteps = 120;
	/** A jump this far is another ball, not the same one flying (cm). */
	constexpr double SameBall = 40000.0;
}

void FBW1Hud::Set(const FBW1HudRaw& InState)
{
	State = InState;
	const double Now = FPlatformTime::Seconds();
	const int32 Count = FMath::Min<int32>(State.GlowCount, UE_ARRAY_COUNT(State.Glows));
	// Each ball goes on with the tail of the one nearest to where it was.
	TArray<FGlow> Next;
	TArray<bool> Taken;
	Taken.Init(false, Glows.Num());
	for (int32 g = 0; g < Count; ++g)
	{
		const FVector At(State.Glows[g][0], State.Glows[g][1], State.Glows[g][2]);
		int32 Best = INDEX_NONE;
		double BestDistance = SameBall;
		for (int32 i = 0; i < Glows.Num(); ++i)
		{
			const double D = Glows[i].Steps.IsEmpty() ? BestDistance : FVector::Distance(Glows[i].Steps.Last().At, At);
			if (!Taken[i] && D < BestDistance)
			{
				Best = i;
				BestDistance = D;
			}
		}
		FGlow Glow;
		if (Best != INDEX_NONE)
		{
			Taken[Best] = true;
			Glow = MoveTemp(Glows[Best]);
		}
		if (Glow.Steps.IsEmpty() || !Glow.Steps.Last().At.Equals(At, 1.0))
		{
			Glow.Steps.Add({ Now, At });
		}
		while (Glow.Steps.Num() > MaxSteps || (Glow.Steps.Num() > 2 && Now - Glow.Steps[0].Time > TailSeconds + 0.5))
		{
			Glow.Steps.RemoveAt(0);
		}
		Next.Add(MoveTemp(Glow));
	}
	Glows = MoveTemp(Next);
}

void FBW1Hud::Clear()
{
	FMemory::Memzero(State);
	Glows.Reset();
}

FVector FBW1Hud::Blended(const FGlow& Glow, double Now)
{
	const int32 N = Glow.Steps.Num();
	if (N < 2)
	{
		return N ? Glow.Steps[0].At : FVector::ZeroVector;
	}
	// As the camera: from the step before towards the last, over one step's interval.
	const FGlow::FStep &From = Glow.Steps[N - 2], &To = Glow.Steps[N - 1];
	const double Interval = FMath::Clamp(To.Time - From.Time, 1.0 / 120.0, 0.25);
	return FMath::Lerp(From.At, To.At, FMath::Clamp((Now - To.Time) / Interval, 0.0, 1.0));
}

void FBW1Hud::Draw(UCanvas* Canvas, const FBox2D& Rect, double Seconds, FProject Project, FGround Ground)
{
	// The rings round each player's influence: a curtain on the ground, brightest at
	// its foot.
	for (uint32 r = 0; r < FMath::Min<uint32>(State.RingCount, UE_ARRAY_COUNT(State.Rings)); ++r)
	{
		const FBW1RingRaw& Ring = State.Rings[r];
		const FLinearColor Color = Argb(Ring.Color);
		constexpr int32 Columns = 240;
		constexpr double Rows[] = { 0.0, 1500.0, 4000.0 };
		constexpr float Fade[] = { 1.f, 0.55f, 0.f };
		TArray<FCanvasUVTri> Tris;
		bool bLast = false;
		FVector2D Last[3];
		for (int32 i = 0; i <= Columns; ++i)
		{
			const double A = UE_TWO_PI * i / Columns;
			const double X = Ring.Centre[0] + Ring.Radius * FMath::Cos(A);
			const double Y = Ring.Centre[1] + Ring.Radius * FMath::Sin(A);
			const double Z = Ground(X, Y);
			FVector2D Now[3];
			bool bNow = true;
			for (int32 k = 0; k < 3 && bNow; ++k)
			{
				bNow = Project(FVector(X, Y, Z + Rows[k]), Now[k]);
			}
			if (bNow && bLast)
			{
				for (int32 k = 0; k < 2; ++k)
				{
					const FLinearColor Low = Color.CopyWithNewOpacity(Color.A * Fade[k]);
					const FLinearColor High = Color.CopyWithNewOpacity(Color.A * Fade[k + 1]);
					FCanvasUVTri T;
					T.V0_Pos = Last[k]; T.V1_Pos = Now[k]; T.V2_Pos = Now[k + 1];
					T.V0_Color = Low; T.V1_Color = Low; T.V2_Color = High;
					Tris.Add(T);
					T.V0_Pos = Last[k]; T.V1_Pos = Now[k + 1]; T.V2_Pos = Last[k + 1];
					T.V0_Color = Low; T.V1_Color = High; T.V2_Color = High;
					Tris.Add(T);
				}
			}
			bLast = bNow;
			FMemory::Memcpy(Last, Now, sizeof(Now));
		}
		if (!Tris.IsEmpty())
		{
			FCanvasTriangleItem Item(Tris, Canvas->DefaultTexture->GetResource());
			Item.BlendMode = SE_BLEND_Translucent;
			Canvas->DrawItem(Item);
		}
	}

	// Balls of fire: a white-hot core in an orange glow, sized as seen from here, with
	// the way they have come trailing behind.
	const double Now = FPlatformTime::Seconds();
	for (const FGlow& Glow : Glows)
	{
		if (Glow.Steps.IsEmpty())
		{
			continue;
		}
		const FVector At = Blended(Glow, Now);
		constexpr double Core = 900.0, Halo = 2400.0;
		FVector2D Centre, Edge;
		if (!Project(At, Centre) || !Project(At + FVector(0, 0, Core), Edge))
		{
			continue;
		}
		const double R = FVector2D::Distance(Centre, Edge);
		TArray<FCanvasUVTri> Tris;
		// The tail: a ribbon from the ball back along its steps, narrowing and fading out.
		TArray<FVector> Way;
		Way.Add(At);
		for (int32 i = Glow.Steps.Num() - 1; i >= 0 && Now - Glow.Steps[i].Time < TailSeconds; --i)
		{
			if (!Glow.Steps[i].At.Equals(Way.Last(), 1.0))
			{
				Way.Add(Glow.Steps[i].At);
			}
		}
		struct FJoint
		{
			FVector2D At;
			double Fade;
		};
		TArray<FJoint> Joints;
		double Walked = 0.0, Total = 0.0;
		for (int32 i = 1; i < Way.Num(); ++i)
		{
			Total += FVector::Distance(Way[i - 1], Way[i]);
		}
		for (int32 i = 0; i < Way.Num(); ++i)
		{
			FVector2D On;
			if (i > 0)
			{
				Walked += FVector::Distance(Way[i - 1], Way[i]);
			}
			if (Project(Way[i], On))
			{
				Joints.Add({ On, Total > 0.0 ? 1.0 - Walked / Total : 1.0 });
			}
		}
		for (int32 i = 0; i + 1 < Joints.Num(); ++i)
		{
			const FVector2D Along = (Joints[i + 1].At - Joints[i].At).GetSafeNormal();
			const FVector2D Across(-Along.Y, Along.X);
			const auto Side = [&](const FJoint& J, double Sign) { return J.At + Across * Sign * R * (0.15 + 1.1 * J.Fade); };
			const auto Hot = [](double Fade) { return FLinearColor(1.f, float(0.25 + 0.5 * Fade), float(0.05 + 0.2 * Fade), float(0.85 * Fade * Fade)); };
			FCanvasUVTri T;
			T.V0_Pos = Side(Joints[i], 1.0); T.V1_Pos = Side(Joints[i], -1.0); T.V2_Pos = Side(Joints[i + 1], -1.0);
			T.V0_Color = T.V1_Color = Hot(Joints[i].Fade); T.V2_Color = Hot(Joints[i + 1].Fade);
			Tris.Add(T);
			T.V0_Pos = Side(Joints[i], 1.0); T.V1_Pos = Side(Joints[i + 1], -1.0); T.V2_Pos = Side(Joints[i + 1], 1.0);
			T.V0_Color = Hot(Joints[i].Fade); T.V1_Color = T.V2_Color = Hot(Joints[i + 1].Fade);
			Tris.Add(T);
		}
		constexpr int32 Sides = 32;
		const auto Ring = [&](double From, double To, FLinearColor Inner, FLinearColor Outer)
		{
			for (int32 i = 0; i < Sides; ++i)
			{
				const double A0 = UE_TWO_PI * i / Sides, A1 = UE_TWO_PI * (i + 1) / Sides;
				const FVector2D D0(FMath::Cos(A0), FMath::Sin(A0)), D1(FMath::Cos(A1), FMath::Sin(A1));
				FCanvasUVTri T;
				T.V0_Pos = Centre + D0 * From; T.V1_Pos = Centre + D0 * To; T.V2_Pos = Centre + D1 * To;
				T.V0_Color = Inner; T.V1_Color = Outer; T.V2_Color = Outer;
				Tris.Add(T);
				T.V0_Pos = Centre + D0 * From; T.V1_Pos = Centre + D1 * To; T.V2_Pos = Centre + D1 * From;
				T.V0_Color = Inner; T.V1_Color = Outer; T.V2_Color = Inner;
				Tris.Add(T);
			}
		};
		// White-hot at the centre, through yellow to the orange of its edge, then a red glow.
		Ring(0.0, R * 0.6, FLinearColor(1.f, 1.f, 0.95f, 1.f), FLinearColor(1.f, 0.95f, 0.7f, 1.f));
		Ring(R * 0.6, R, FLinearColor(1.f, 0.95f, 0.7f, 1.f), FLinearColor(1.f, 0.55f, 0.15f, 0.95f));
		Ring(R, R * Halo / Core, FLinearColor(1.f, 0.4f, 0.08f, 0.75f), FLinearColor(0.9f, 0.1f, 0.02f, 0.f));
		FCanvasTriangleItem Item(Tris, Canvas->DefaultTexture->GetResource());
		Item.BlendMode = SE_BLEND_Translucent;
		Canvas->DrawItem(Item);
	}

	const double S = Rect.GetSize().X / GameWidth;
	const double GameHeight = Rect.GetSize().Y / S;
	const auto At = [&](double X, double Y) { return Rect.Min + FVector2D(X, Y) * S; };

	// The cinematic bars slide in from the top and bottom.
	if (State.Bars > 0.f)
	{
		const double Bar = FMath::Max(0.0, (GameHeight - GameWidth * WideAspect) * 0.5 * State.Bars);
		Canvas->SetDrawColor(FColor::Black);
		Canvas->DrawTile(Canvas->DefaultTexture, Rect.Min.X, Rect.Min.Y, Rect.GetSize().X, Bar * S, 0, 0, 1, 1);
		Canvas->DrawTile(Canvas->DefaultTexture, Rect.Min.X, Rect.Max.Y - Bar * S, Rect.GetSize().X, Bar * S, 0, 0, 1, 1);
	}

	// Subtitles: a dark band, the newest line on top and the older ones smaller below.
	if (State.LineCount > 0)
	{
		const int32* Box = State.TextBox;
		FCanvasTileItem Band(At(Box[0], Box[1]), FVector2D(Box[2] - Box[0], Box[3] - Box[1]) * S, FLinearColor(0, 0, 0, 0.5f));
		Band.BlendMode = SE_BLEND_Translucent;
		Canvas->DrawItem(Band);
		double Y = Box[1] + 6.0;
		for (uint32 i = 0; i < FMath::Min<uint32>(State.LineCount, UE_ARRAY_COUNT(State.Lines)); ++i)
		{
			const FBW1LineRaw& Line = State.Lines[i];
			const FString String(reinterpret_cast<const UTF16CHAR*>(Line.Text));
			const FSlateFontInfo FontInfo = Font(Line.Size * 0.8 * S);
			const double W = Width(String, FontInfo);
			Text(Canvas, String, FontInfo, FVector2D(At(GameWidth * 0.5, Y).X - W * 0.5, At(0, Y).Y), Argb(Line.Color), S);
			Y += Line.Size * 1.05;
		}
	}

	// Prompts: a picture of the mouse with the button to press lit, and what it does.
	for (uint32 i = 0; i < FMath::Min<uint32>(State.PromptCount, UE_ARRAY_COUNT(State.Prompts)); ++i)
	{
		const FBW1PromptRaw& P = State.Prompts[i];
		const FString String(reinterpret_cast<const UTF16CHAR*>(P.Text));
		const FLinearColor Color = Argb(P.Color);
		if (P.Flags & KeyCap)
		{
			// A key of the keyboard, as the game draws it: a pale cap on a darker base, the
			// key's name on it. Its right edge is at the prompt's spot, centred on it.
			constexpr double CapHeight = 18.0, Base = 5.0, Pad = 7.0, KeyText = 10.0;
			const FSlateFontInfo KeyFont = Font(KeyText * S);
			const double Wide = Width(String, KeyFont) / S + 2.0 * Pad;
			const FVector2D Corner(P.X - 3.0 - Wide, P.Y - CapHeight * 0.5 - 1.0);
			const float Fade = Argb(P.Tint).A;
			const auto Plate = [&](FVector2D From, FVector2D Size, FLinearColor C)
			{
				FCanvasTileItem Item(At(From.X, From.Y), Size * S, C);
				Item.BlendMode = SE_BLEND_Translucent;
				Canvas->DrawItem(Item);
			};
			Plate(Corner + FVector2D(-1.0, 1.0), FVector2D(Wide + 2.0, CapHeight + Base), FLinearColor(0.10f, 0.08f, 0.04f, Fade));
			Plate(Corner + FVector2D(0.0, Base), FVector2D(Wide, CapHeight - Base * 0.4), FLinearColor(0.33f, 0.28f, 0.17f, Fade));
			Plate(Corner, FVector2D(Wide, CapHeight - 1.0), FLinearColor(0.74f, 0.71f, 0.58f, Fade));
			Plate(Corner + FVector2D(0.0, CapHeight * 0.55), FVector2D(Wide, CapHeight * 0.45 - 1.0), FLinearColor(0.82f, 0.80f, 0.68f, Fade));
			Text(Canvas, String, KeyFont, At(Corner.X + Pad, Corner.Y + (CapHeight - KeyText) * 0.5 - 1.0), FLinearColor(0.1f, 0.08f, 0.05f, Fade), 0.0);
			continue;
		}
		const FSlateFontInfo FontInfo = Font(PromptText * 0.8 * S);
		const double TextW = String.IsEmpty() ? 0.0 : Width(String, FontInfo) / S;
		const double Icon = P.Icon > 0 && P.Icon < 128 ? P.Icon : 24.0;
		const bool bArrows = (P.Flags & Arrows) == Arrows;
		FVector2D IconAt, TextAt;
		if (P.Flags & AtHand)
		{
			// Beside the hand, on whichever side has room.
			const double X = FMath::Clamp<double>(P.X + HandShift.X, 0.0, GameWidth - Icon);
			const double Y = FMath::Clamp<double>(P.Y + HandShift.Y, 0.0, GameHeight - Icon);
			if (P.Left)
			{
				IconAt = FVector2D(X - 13.0 - (bArrows ? 12.0 : 0.0), Y);
				TextAt = FVector2D(IconAt.X - (bArrows ? 15.0 : 0.0) - TextW, Y + 4.0);
			}
			else
			{
				TextAt = FVector2D(X - 12.0, Y + 4.0);
				IconAt = FVector2D(TextAt.X + TextW, Y);
			}
		}
		else
		{
			// Its own spot is the picture's right edge, centred on it.
			IconAt = FVector2D(P.X - Icon, P.Y - Icon * 0.5);
			TextAt = FVector2D(IconAt.X - TextW, P.Y - PromptText * 0.5);
		}
		const FLinearColor Tint = Argb(P.Tint, Color.A);
		if (P.Mouse != 3 && Mouse)
		{
			// The picture with the button lit or not: blinking ones flash it.
			const double T = FMath::Fmod(Seconds, 1.0);
			const bool bLit = P.Mode == 1 ? T < 0.5 : P.Mode == 2 ? (T < 0.15 || (T > 0.3 && T < 0.45)) : true;
			int32 Cell = 0;
			switch (P.Button)
			{
			case 1:
			case 2: Cell = (bLit ? 1 : 0) + 4 * P.Mouse; break;
			case 3: Cell = 2 + 4 * P.Mouse; break;
			case 4: Cell = 3 + 4 * P.Mouse; break;
			default: Cell = 4 * P.Mouse; break;
			}
			Cell = FMath::Clamp(Cell, 0, 15);
			FVector2D UV0((Cell & 3) * 0.25, (Cell >> 2) * 0.25), UV1 = UV0 + FVector2D(0.25);
			if (P.Button == 1)
			{
				// The left button is the right one's picture mirrored.
				Swap(UV0.X, UV1.X);
			}
			Tile(Canvas, Mouse, At(IconAt.X, IconAt.Y), FVector2D(Icon * S), UV0, UV1, Tint);
		}
		if (bArrows && Atmos)
		{
			struct FArrow { double X, Y, U0, V0, U1, V1; };
			static const FArrow Four[] = {
				{ -15, 3, 0.7539, 0.1289, 0.8711, 0.2461 },
				{ 21, 3, 0.8789, 0.0039, 0.9961, 0.1211 },
				{ 3, -15, 0.7539, 0.0039, 0.8711, 0.1211 },
				{ 3, 21, 0.8789, 0.1289, 0.9961, 0.2461 },
			};
			for (const FArrow& A : Four)
			{
				Tile(Canvas, Atmos, At(IconAt.X + A.X, IconAt.Y + A.Y), FVector2D(17.0 * S), FVector2D(A.U0, A.V0), FVector2D(A.U1, A.V1), Tint);
			}
		}
		if (!String.IsEmpty())
		{
			Text(Canvas, String, FontInfo, At(TextAt.X, TextAt.Y), Color, S);
		}
	}
}
