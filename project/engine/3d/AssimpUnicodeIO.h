// 役割: AssimpがWindowsのUnicodeパスでファイルを開けるよう、パス解決とファイルI/Oを提供する。
#pragma once

#include "../utility/StringUtility.h"

#include <assimp/IOStream.hpp>
#include <assimp/IOSystem.hpp>

#include <cstring>
#include <filesystem>
#include <fstream>
#include <utility>

// ファイルハンドルを所有し、ストリームの破棄時に閉じる。
class AssimpUnicodeStream final : public Assimp::IOStream {
public:
	explicit AssimpUnicodeStream(
		const std::filesystem::path& path,
		const char* mode
	) {
		std::ios_base::openmode openMode = std::ios_base::binary;
		if (std::strchr(mode, 'r')) {
			openMode |= std::ios_base::in;
		}
		if (std::strchr(mode, 'w')) {
			openMode |= std::ios_base::out | std::ios_base::trunc;
		}
		if (std::strchr(mode, 'a')) {
			openMode |= std::ios_base::out | std::ios_base::app;
		}
		writable_ = (openMode & std::ios_base::out) != std::ios_base::openmode{};
		file_.open(path, openMode);

		// FileSize が返すのはオープン直後に取得したサイズ。取得できなければ 0 とする。
		std::error_code error;
		fileSize_ = std::filesystem::file_size(path, error);
		if (error) {
			fileSize_ = 0;
		}
	}

	bool IsOpen() const {
		return file_.is_open();
	}

	// 読み取れた完全な要素の数を返す。サイズや要素数が 0、または未オープンなら 0 を返す。
	size_t Read(void* buffer, size_t size, size_t count) override {
		if (size == 0 || count == 0 || !file_.is_open()) {
			return 0;
		}
		file_.read(static_cast<char*>(buffer), static_cast<std::streamsize>(size * count));
		return static_cast<size_t>(file_.gcount()) / size;
	}

	// 書き込み後もストリームが正常なら要求した要素数を返し、失敗時は 0 を返す。
	size_t Write(const void* buffer, size_t size, size_t count) override {
		if (size == 0 || count == 0 || !file_.is_open()) {
			return 0;
		}
		file_.write(
			static_cast<const char*>(buffer),
			static_cast<std::streamsize>(size * count)
		);
		return file_.good() ? count : 0;
	}

	// 読み取り位置を移動し、書き込み可能な場合は書き込み位置にも同じオフセットと起点を適用する。
	aiReturn Seek(size_t offset, aiOrigin origin) override {
		if (!file_.is_open()) {
			return aiReturn_FAILURE;
		}

		std::ios_base::seekdir direction = std::ios_base::beg;
		switch (origin) {
		case aiOrigin_CUR:
			direction = std::ios_base::cur;
			break;
		case aiOrigin_END:
			direction = std::ios_base::end;
			break;
		case aiOrigin_SET:
		default:
			break;
		}

		// EOF や読み取り失敗の後も位置を指定し直せるよう、先に状態フラグを解除する。
		file_.clear();
		file_.seekg(static_cast<std::streamoff>(offset), direction);
		if (writable_) {
			file_.seekp(static_cast<std::streamoff>(offset), direction);
		}
		return file_.fail() ? aiReturn_FAILURE : aiReturn_SUCCESS;
	}

	// 読み取り位置をバイト単位で返す。位置を取得できない場合も 0 を返す。
	size_t Tell() const override {
		if (!file_.is_open()) {
			return 0;
		}
		const std::streampos position = file_.tellg();
		return position == std::streampos(-1)
			? 0
			: static_cast<size_t>(position);
	}

	size_t FileSize() const override {
		return static_cast<size_t>(fileSize_);
	}

	void Flush() override {
		file_.flush();
	}

private:
	mutable std::fstream file_;
	uintmax_t fileSize_ = 0;
	bool writable_ = false;
};

class AssimpUnicodeIOSystem final : public Assimp::IOSystem {
public:
	explicit AssimpUnicodeIOSystem(std::filesystem::path rootDirectory)
		: rootDirectory_(std::move(rootDirectory)) {
	}

	bool Exists(const char* file) const override {
		std::error_code error;
		return std::filesystem::exists(
			ResolvePath(file),
			error
		);
	}

	char getOsSeparator() const override {
		return '/';
	}

	// 開けたストリームは Close で破棄する。オープンに失敗すると nullptr を返す。
	Assimp::IOStream* Open(const char* file, const char* mode = "rb") override {
		AssimpUnicodeStream* stream = new AssimpUnicodeStream(
			ResolvePath(file),
			mode ? mode : "rb"
		);
		if (!stream->IsOpen()) {
			delete stream;
			return nullptr;
		}
		return stream;
	}

	void Close(Assimp::IOStream* file) override {
		delete file;
	}

private:
	// 相対パスは Assimp の現在ディレクトリを優先し、未設定なら読み込み元のルートを使う。
	std::filesystem::path ResolvePath(const char* file) const {
		const std::filesystem::path requestedPath =
			StringUtility::ToPath(file ? file : "");
		if (requestedPath.is_absolute() || CurrentDirectory().empty()) {
			return requestedPath.is_absolute()
				? requestedPath
				: (rootDirectory_ / requestedPath).lexically_normal();
		}
		return (
			StringUtility::ToPath(CurrentDirectory()) / requestedPath
		).lexically_normal();
	}

	std::filesystem::path rootDirectory_;
};
