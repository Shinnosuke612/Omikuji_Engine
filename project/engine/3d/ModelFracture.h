// 役割: 静的モデルから作る破片の値型、CPU生成、検証、派生素材の入出力を定義する。
#pragma once

#include <cstdint>
#include "Model.h"

namespace ModelFracture {
inline constexpr uint32_t kCutMaterial = UINT32_MAX;
inline constexpr uint32_t kMaxPieces = 32;

struct Recipe {
	uint32_t pieceCount = 8;
	uint32_t seed = 1;
	Vector4 cutColor{0.48f, 0.48f, 0.48f, 1.0f};
	// 空なら全モデル。指定時は元の ModelData::subMeshes の番号。
	std::vector<uint32_t> subMeshes;
};

struct Piece {
	Vector3 pivot{};
	// 位置はpivot相対。軸・UV・面順は読み込み済み原本と同じ。
	std::vector<Model::VertexData> vertices;
	std::vector<uint32_t> indices;
	std::vector<Model::SubMesh> subMeshes; // 断面だけkCutMaterial。外面は元の材質番号。
};

struct Asset {
	std::string sourceModel; // resources/ 付きProject相対UTF-8。
	std::string sourceIdentity;
	Recipe recipe;
	std::vector<Piece> pieces;
	// 発生時の並進初速に一度だけ掛ける無次元倍率。有限の0.25～4.0。v1読込は1.0。
	float initialSpeedScale = 1.0f;
};

// CPU準備済みの原本を借用する。全関数は診断を更新し、成功時だけoutを置き換える。
bool Generate(const std::string& sourceModel, const Model::ModelData& source,
	const Recipe& recipe, Asset& out, std::string& diagnostic);
bool Validate(const Asset& asset, const Model::ModelData& source, std::string& diagnostic);
// Editor再開用。形式・飛散初速設定・原本パスを確認し、形状の検証はLoadで行う。
bool ReadSourceModel(const std::string& path, std::string& outSourceModel, std::string& diagnostic);
// Loadは指定原本の参照と形状識別値を照合する。Saveは検証後に派生ファイルを置換する。
bool Load(const std::string& path, const std::string& sourceModel, const Model::ModelData& source,
	Asset& out, std::string& diagnostic);
bool Save(const std::string& path, const Asset& asset, const Model::ModelData& source,
	std::string& diagnostic);
// 新規公開用。同名は変更せず失敗する。倍率1.0はv1、それ以外はv2で保存する。
bool SaveNew(const std::string& path, const Asset& asset, const Model::ModelData& source,
	std::string& diagnostic);
}
