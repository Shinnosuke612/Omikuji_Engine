// 役割: Windows GDIの同梱・システム書体でText bitmapを生成する。
#include "TextRasterizer.h"
#include "../utility/EditableResourcePath.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <string_view>
#include <vector>

#include <windows.h>
#pragma comment(lib, "gdi32.lib")

namespace {
	constexpr DWORD kPrivateFontFlags = FR_PRIVATE | FR_NOT_ENUM;

	struct PrivateFontRegistration {
		std::once_flag once;
		std::vector<std::filesystem::path> files;
		bool registered = false;

		~PrivateFontRegistration() {
			if (registered) for (const auto& file : files) RemoveFontResourceExW(file.c_str(), kPrivateFontFlags, nullptr);
		}
	};

	uint16_t ReadUInt16(const uint8_t* data) {
		return static_cast<uint16_t>((data[0] << 8) | data[1]);
	}

	uint32_t ReadUInt32(const uint8_t* data) {
		return (uint32_t{ReadUInt16(data)} << 16) | ReadUInt16(data + 2);
	}

	std::string ReadTrueTypeFamily(const std::filesystem::path& path) {
		std::ifstream input(path, std::ios::binary | std::ios::ate);
		if (!input) return {};
		const auto fileSize = static_cast<std::streamoff>(input.tellg());
		std::array<uint8_t, 12> header{};
		input.seekg(0);
		if (!input.read(reinterpret_cast<char*>(header.data()), header.size()) ||
			(ReadUInt32(header.data()) != 0x00010000 && ReadUInt32(header.data()) != 0x74727565)) return {};
		std::array<uint8_t, 16> entry{};
		for (unsigned index = 0; index < ReadUInt16(header.data() + 4); ++index) {
			if (!input.read(reinterpret_cast<char*>(entry.data()), entry.size())) return {};
			if (std::memcmp(entry.data(), "name", 4) != 0) continue;
			const std::streamoff offset = ReadUInt32(entry.data() + 8);
			const auto size = ReadUInt32(entry.data() + 12);
			// OSに登録せず名前だけを読む。破損TTFでもファイル外参照や大きな確保を避ける。
			if (size < 6 || size > 4 * 1024 * 1024 || offset > fileSize || size > fileSize - offset) return {};
			std::vector<uint8_t> table(size);
			input.seekg(offset);
			if (!input.read(reinterpret_cast<char*>(table.data()), size) || ReadUInt16(table.data()) > 1) return {};
			const size_t count = ReadUInt16(table.data() + 2);
			const size_t storage = ReadUInt16(table.data() + 4);
			if (storage < 6 + 12 * count || storage > table.size()) return {};
			int bestPriority = 0;
			std::string family;
			for (size_t record = 0; record < count; ++record) {
				const auto* name = table.data() + 6 + 12 * record;
				const auto platform = ReadUInt16(name);
				const auto encoding = ReadUInt16(name + 2);
				const auto language = ReadUInt16(name + 4);
				if (ReadUInt16(name + 6) != 1 || (platform != 0 &&
					(platform != 3 || (encoding != 0 && encoding != 1 && encoding != 10)))) continue;
				const int priority = platform == 0 ? 1 : language == 0x0409 ? 3 : 2;
				const size_t length = ReadUInt16(name + 8);
				const size_t start = storage + ReadUInt16(name + 10);
				if (priority <= bestPriority || !length || length % 2 || length / 2 >= LF_FACESIZE ||
					start > table.size() || length > table.size() - start) continue;
				std::wstring wide;
				for (size_t byte = 0; byte < length; byte += 2) wide += static_cast<wchar_t>(ReadUInt16(table.data() + start + byte));
				if (wide.find(L'\0') != std::wstring::npos) continue;
				char utf8[LF_FACESIZE * 4]{};
				const auto bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, wide.data(),
					static_cast<int>(wide.size()), utf8, sizeof(utf8), nullptr, nullptr);
				if (bytes <= 0) continue;
				family.assign(utf8, bytes);
				bestPriority = priority;
			}
			return family;
		}
		return {};
	}

	auto& BundledFonts() {
		static auto fonts = [] {
			std::map<std::string, PrivateFontRegistration, std::less<>> result;
			std::error_code error;
			const auto root = EditableResourcePath::Resolve(L"resources/font");
			for (std::filesystem::recursive_directory_iterator it(root, std::filesystem::directory_options::skip_permission_denied, error), end;
				!error && it != end; it.increment(error)) {
				std::error_code entryError;
				if (!std::filesystem::is_regular_file(it->symlink_status(entryError)) || entryError ||
					CompareStringOrdinal(it->path().extension().c_str(), -1, L".ttf", -1, TRUE) != CSTR_EQUAL) continue;
				auto family = ReadTrueTypeFamily(it->path());
				if (!family.empty()) result[std::move(family)].files.push_back(it->path());
			}
		for (auto& entry : result) std::sort(entry.second.files.begin(), entry.second.files.end());
			return result;
		}();
		return fonts;
	}

	bool RegisterFontIfBundled(std::string_view family) {
		auto& fonts = BundledFonts();
		const auto found = fonts.find(family);
		if (found == fonts.end()) return true;

		// 同名のRegular/Boldなどは一括登録し、GDIにウェイトの選択を任せる。
		auto& registration = found->second;
		std::call_once(registration.once, [&] {
			std::erase_if(registration.files, [](const auto& file) {
				return AddFontResourceExW(file.c_str(), kPrivateFontFlags, nullptr) == 0;
			});
			registration.registered = !registration.files.empty();
		});
		return registration.registered;
	}

	std::wstring ToWide(std::string_view value) {
		if (value.empty()) {
			return {};
		}
		const int length = MultiByteToWideChar(
			CP_UTF8,
			MB_ERR_INVALID_CHARS,
			value.data(),
			static_cast<int>(value.size()),
			nullptr,
			0
		);
		if (length <= 0) {
			return {};
		}
		std::wstring result(static_cast<size_t>(length), L'\0');
		MultiByteToWideChar(
			CP_UTF8,
			MB_ERR_INVALID_CHARS,
			value.data(),
			static_cast<int>(value.size()),
			result.data(),
			length
		);
		return result;
	}

	BYTE ToByte(float value) {
		return static_cast<BYTE>(std::round(std::clamp(value, 0.0f, 1.0f) * 255.0f));
	}

	void CompositeMask(
		std::vector<uint8_t>& destination,
		const uint8_t* mask,
		size_t pixelCount,
		const Vector4& color,
		float opacity
	) {
		const float sourceRed = std::clamp(color.x, 0.0f, 1.0f);
		const float sourceGreen = std::clamp(color.y, 0.0f, 1.0f);
		const float sourceBlue = std::clamp(color.z, 0.0f, 1.0f);
		const float sourceOpacity =
			std::clamp(color.w, 0.0f, 1.0f) * std::clamp(opacity, 0.0f, 1.0f);
		for (size_t index = 0; index < pixelCount; ++index) {
			const float maskAlpha = static_cast<float>(mask[index]) / 255.0f;
			const float sourceAlpha = maskAlpha * sourceOpacity;
			if (sourceAlpha <= 0.0f) {
				continue;
			}
			uint8_t* destinationPixel = destination.data() + index * 4;
			const float destinationAlpha = static_cast<float>(destinationPixel[3]) / 255.0f;
			const float outputAlpha = sourceAlpha + destinationAlpha * (1.0f - sourceAlpha);
			const float destinationBlue = static_cast<float>(destinationPixel[0]) / 255.0f;
			const float destinationGreen = static_cast<float>(destinationPixel[1]) / 255.0f;
			const float destinationRed = static_cast<float>(destinationPixel[2]) / 255.0f;
			if (outputAlpha > 0.0f) {
				destinationPixel[0] = ToByte((sourceBlue * sourceAlpha +
					destinationBlue * destinationAlpha * (1.0f - sourceAlpha)) / outputAlpha);
				destinationPixel[1] = ToByte((sourceGreen * sourceAlpha +
					destinationGreen * destinationAlpha * (1.0f - sourceAlpha)) / outputAlpha);
				destinationPixel[2] = ToByte((sourceRed * sourceAlpha +
					destinationRed * destinationAlpha * (1.0f - sourceAlpha)) / outputAlpha);
			}
			destinationPixel[3] = ToByte(outputAlpha);
		}
	}
}

const std::vector<std::string>& TextRasterizer::BundledFontFamilies() {
	static const auto families = [] {
		std::vector<std::string> result;
		for (const auto& entry : BundledFonts()) result.push_back(entry.first);
		return result;
	}();
	return families;
}

bool TextRasterizer::Rasterize(const Settings& settings, Bitmap& bitmap) const {
	bitmap = {};
	const std::wstring text = ToWide(settings.text);
	if (text.empty()) {
		return false;
	}

	std::string_view requestedFamily = settings.fontFamily;
	if (requestedFamily == "Fira Mono" && std::any_of(text.begin(), text.end(), [](wchar_t character) {
		return (character >= 0x2E80 && character <= 0x9FFF) || (character >= 0xF900 && character <= 0xFAFF) ||
			(character >= 0xFF00 && character <= 0xFFEF) || (character >= 0xD840 && character <= 0xD8FF);
	})) {
		// Fira Monoは和字を持たない。GDIの既存折返し・計測と揃えるため同じ書体で文字欄全体を描く。
		requestedFamily = BundledFonts().contains("Noto Sans JP") ? "Noto Sans JP" : "Yu Gothic UI";
	}
	if (requestedFamily.empty() || !RegisterFontIfBundled(requestedFamily)) requestedFamily = "Yu Gothic UI";
	const std::wstring family = ToWide(requestedFamily);
	HDC deviceContext = CreateCompatibleDC(nullptr);
	if (!deviceContext) {
		return false;
	}
	HFONT font = CreateFontW(
		-static_cast<LONG>(std::round(std::clamp(settings.fontSize, 1.0f, 512.0f))),
		0,
		0,
		0,
		settings.bold ? FW_BOLD : FW_NORMAL,
		settings.italic ? TRUE : FALSE,
		FALSE,
		FALSE,
		DEFAULT_CHARSET,
		OUT_DEFAULT_PRECIS,
		CLIP_DEFAULT_PRECIS,
		CLEARTYPE_QUALITY,
		DEFAULT_PITCH | FF_DONTCARE,
		family.c_str()
	);
	if (!font) {
		DeleteDC(deviceContext);
		return false;
	}
	const HGDIOBJ previousFont = SelectObject(deviceContext, font);
	SetBkMode(deviceContext, TRANSPARENT);
	SetTextCharacterExtra(
		deviceContext,
		static_cast<int>(std::round(settings.characterSpacing))
	);

	UINT flags = DT_NOPREFIX | DT_EXPANDTABS;
	if (settings.wordWrap) {
		flags |= DT_WORDBREAK;
	}
	if (settings.horizontalAlignment == "Center") {
		flags |= DT_CENTER;
	} else if (settings.horizontalAlignment == "Right") {
		flags |= DT_RIGHT;
	} else {
		flags |= DT_LEFT;
	}
	if (settings.overflowMode == "Ellipsis") {
		flags |= DT_END_ELLIPSIS;
	}

	const int requestedWidth = settings.layoutSize.x > 0.0f
		? static_cast<int>(std::ceil(settings.layoutSize.x)) : 4096;
	RECT measuredRect{ 0, 0, requestedWidth, 4096 };
	DrawTextW(
		deviceContext,
		text.c_str(),
		static_cast<int>(text.size()),
		&measuredRect,
		flags | DT_CALCRECT
	);
	const int contentWidth = (std::max)(static_cast<int>(measuredRect.right - measuredRect.left), 1);
	const int contentHeight = (std::max)(static_cast<int>(measuredRect.bottom - measuredRect.top), 1);
	const int layoutWidth = settings.layoutSize.x > 0.0f
		? static_cast<int>(std::ceil(settings.layoutSize.x)) : contentWidth;
	const int layoutHeight = settings.layoutSize.y > 0.0f
		? static_cast<int>(std::ceil(settings.layoutSize.y))
		: (std::max)(1, static_cast<int>(std::ceil(
			contentHeight * std::clamp(settings.lineSpacing, 0.1f, 8.0f)
		)));
	const float outlineWidth = settings.outlineEnabled && std::isfinite(settings.outlineWidth)
		? std::clamp(settings.outlineWidth, 0.0f, 32.0f) : 0.0f;
	const int outlinePadding = static_cast<int>(std::ceil(outlineWidth));
	const int shadowPadding = settings.shadowEnabled
		? static_cast<int>(std::ceil((std::max)(
			std::abs(settings.shadowOffset.x), std::abs(settings.shadowOffset.y)
		)))
		: 0;
	const int padding = outlinePadding + shadowPadding + 2;
	const int width = (std::min)(layoutWidth + padding * 2, 4096);
	const int height = (std::min)(layoutHeight + padding * 2, 4096);

	BITMAPINFO bitmapInfo{};
	bitmapInfo.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
	bitmapInfo.bmiHeader.biWidth = width;
	bitmapInfo.bmiHeader.biHeight = -height;
	bitmapInfo.bmiHeader.biPlanes = 1;
	bitmapInfo.bmiHeader.biBitCount = 32;
	bitmapInfo.bmiHeader.biCompression = BI_RGB;
	void* rawPixels = nullptr;
	HBITMAP dib = CreateDIBSection(
		deviceContext,
		&bitmapInfo,
		DIB_RGB_COLORS,
		&rawPixels,
		nullptr,
		0
	);
	if (!dib || !rawPixels) {
		SelectObject(deviceContext, previousFont);
		DeleteObject(font);
		DeleteDC(deviceContext);
		return false;
	}
	const HGDIOBJ previousBitmap = SelectObject(deviceContext, dib);
	const size_t pixelCount = static_cast<size_t>(width) * static_cast<size_t>(height);
	std::vector<uint8_t> glyphMask(pixelCount);
	std::vector<uint8_t> output(pixelCount * 4, 0);

	std::memset(rawPixels, 0, pixelCount * 4);
	SetTextColor(deviceContext, RGB(255, 255, 255));
	RECT drawRect{padding, padding, padding + layoutWidth, padding + layoutHeight};
	const int unusedHeight = layoutHeight - contentHeight;
	const int verticalShift = settings.verticalAlignment == "Center" ? unusedHeight / 2 :
		settings.verticalAlignment == "Bottom" ? unusedHeight : 0;
	drawRect.top += verticalShift;
	drawRect.bottom += verticalShift;
	DrawTextW(deviceContext, text.c_str(), static_cast<int>(text.size()), &drawRect, flags);
	GdiFlush(); // DIBのメモリを直接読む前に、このスレッドのGDI描画を確定する。
	const auto* source = static_cast<const uint8_t*>(rawPixels);
	int inkLeft = width, inkTop = height, inkRight = 0, inkBottom = 0;
	for (int y = 0; y < height; ++y) {
		for (int x = 0; x < width; ++x) {
			const size_t index = static_cast<size_t>(y) * width + x;
			const auto* pixel = source + index * 4;
			const auto alpha = (std::max)(pixel[0], (std::max)(pixel[1], pixel[2]));
			glyphMask[index] = alpha;
			if (alpha == 0) continue;
			inkLeft = (std::min)(inkLeft, x);
			inkTop = (std::min)(inkTop, y);
			inkRight = (std::max)(inkRight, x + 1);
			inkBottom = y + 1;
		}
	}

	if (inkLeft < inkRight && (settings.shadowEnabled || outlinePadding > 0)) {
		std::vector<uint8_t> effectMask(pixelCount);
		const auto mergeCoverage = [&](int dx, int dy, float coverage) {
			const int firstX = (std::max)(inkLeft, -dx);
			const int lastX = (std::min)(inkRight, width - dx);
			const int firstY = (std::max)(inkTop, -dy);
			const int lastY = (std::min)(inkBottom, height - dy);
			for (int y = firstY; y < lastY; ++y) {
				const size_t row = static_cast<size_t>(y) * width;
				const size_t shifted = static_cast<size_t>(y + dy) * width;
				for (int x = firstX; x < lastX; ++x) {
					auto& pixel = effectMask[shifted + (x + dx)];
					const auto alpha = static_cast<uint8_t>(glyphMask[row + x] * coverage + 0.5f);
					pixel = (std::max)(pixel, alpha);
				}
			}
		};
		if (settings.shadowEnabled) {
			mergeCoverage(static_cast<int>(std::round(settings.shadowOffset.x)),
				static_cast<int>(std::round(settings.shadowOffset.y)), 1.0f);
			CompositeMask(output, effectMask.data(), pixelCount, settings.shadowColor, settings.opacity);
		}
		if (outlinePadding > 0) {
			std::fill(effectMask.begin(), effectMask.end(), 0);
			// 小数の幅は外周の被覆率に反映する。隣接する字画の輪郭が重なっても一度だけ合成する。
			for (int y = -outlinePadding; y <= outlinePadding; ++y) {
				for (int x = -outlinePadding; x <= outlinePadding; ++x) {
					if (x == 0 && y == 0) continue;
					const float distance = std::sqrt(static_cast<float>(x * x + y * y));
					const float coverage = std::clamp(outlineWidth + 1.0f - distance, 0.0f, 1.0f);
					if (coverage > 0.0f) mergeCoverage(x, y, coverage);
				}
			}
			CompositeMask(output, effectMask.data(), pixelCount, settings.outlineColor, settings.opacity);
		}
	}
	CompositeMask(output, glyphMask.data(), pixelCount, settings.color, settings.opacity);

	SelectObject(deviceContext, previousBitmap);
	DeleteObject(dib);
	SelectObject(deviceContext, previousFont);
	DeleteObject(font);
	DeleteDC(deviceContext);

	bitmap.width = static_cast<uint32_t>(width);
	bitmap.height = static_cast<uint32_t>(height);
	bitmap.layoutSize = { static_cast<float>(layoutWidth), static_cast<float>(layoutHeight) };
	bitmap.layoutOrigin = { static_cast<float>(padding), static_cast<float>(padding) };
	bitmap.bgraPixels = std::move(output);
	return true;
}
