// 役割: アニメーションのキー情報、素材の入出力と再生器の契約を定義する。
#pragma once

#include <filesystem>
#include <string>
#include <unordered_map>
#include <vector>

#include "../math/Quaternion.h"
#include "../math/Vector3.h"

template<typename TValue>
struct Keyframe {
	float time;
	TValue value;
};

template<typename TValue>
struct AnimationCurve {
	std::vector<Keyframe<TValue>> keyframes;
};

struct NodeAnimation {
	AnimationCurve<Vector3> translate;
	AnimationCurve<Quaternion> rotate;
	AnimationCurve<Vector3> scale;
};

struct Animation {
	std::string name;
	float duration = 0.0f;
	std::unordered_map<std::string, NodeAnimation> nodeAnimations;

	bool IsValid() const {
		return duration > 0.0f && !nodeAnimations.empty();
	}
};

class Model;

namespace BoneClipAsset {

struct Asset {
	std::string modelPath;
	Animation clip; // 秒単位のキーと、エンジン座標系でのボーンのローカル変形。
};

// modelPathはmodelを読み込んだ論理パス。検証は内蔵クリップの有無に依存しない。
bool Validate(const Asset& asset, const std::string& modelPath, const Model& model, std::string& diagnostic);

// filePathはresources配下のプロジェクト相対JSON。成功時だけoutを置き換える。
bool Load(const std::string& filePath, const std::string& modelPath, const Model& model,
	Asset& out, std::string& diagnostic);

// 検証とJSON生成を終えてから置換する。既存の他形式の素材は上書きしない。
bool Save(const std::string& filePath, const Asset& asset, const std::string& modelPath,
	const Model& model, std::string& diagnostic);

// 共有Modelには書き込まない。回転を正規化し、未編集の曲線は空のまま渡す。
// 成功時だけoutを置き換える。クリップ名の衝突は割当時に扱う。
bool ToAnimation(const Asset& asset, const std::string& modelPath, const Model& model,
	Animation& out, std::string& diagnostic);

// Inspectorとランタイムの登録判定を共通化する。externalNamesは同じAnimatorの先行する有効な素材名。
bool LoadForAnimator(const std::string& filePath, const std::string& modelPath, const Model& model,
	const std::vector<std::string>& externalNames, Animation& out, std::string& diagnostic);

} // namespace BoneClipAsset

enum class AnimationBlendCurve {
	Linear,
	SmoothStep
};

class AnimationPlayer {
public:
	// 内蔵はModelから借用し、追加分は再生器が所有する。追加素材の欠番も添字に含む。
	void SetAnimations(const std::vector<Animation>* animations, std::vector<Animation> appended = {});
	size_t GetClipCount() const;
	const Animation* GetClip(size_t index) const;
	void ClearSelection();
	void SetEnabled(bool enabled) { enabled_ = enabled; }
	void SetPlaying(bool playing) { playing_ = playing; }
	void SetLooping(bool looping) { looping_ = looping; }
	void SetSpeed(float speed) { speed_ = speed; }
	void SetBlendCurve(AnimationBlendCurve curve) { blendCurve_ = curve; }

	bool Play(size_t clipIndex, float transitionDuration, bool restart = true);
	void Reset();
	void Update(float deltaTime);
	void SetTime(float time);

	bool HasAnimations() const;
	bool IsEnabled() const { return enabled_; }
	bool IsPlaying() const { return playing_; }
	bool IsLooping() const { return looping_; }
	bool IsTransitioning() const;
	float GetSpeed() const { return speed_; }
	float GetTime() const { return currentTime_; }
	float GetDuration() const;
	float GetBlendWeight() const;
	size_t GetCurrentClipIndex() const { return currentClipIndex_; }
	AnimationBlendCurve GetBlendCurve() const { return blendCurve_; }
	const Animation* GetCurrentAnimation() const;
	const Animation* GetPreviousAnimation() const;
	float GetPreviousTime() const { return previousTime_; }

private:
	static constexpr size_t kInvalidClipIndex = static_cast<size_t>(-1);

	void AdvanceTime(float& time, const Animation& animation, float deltaTime);

	const std::vector<Animation>* animations_ = nullptr;
	std::vector<Animation> appended_;
	bool hasPlayableClip_ = false;
	size_t currentClipIndex_ = kInvalidClipIndex;
	size_t previousClipIndex_ = kInvalidClipIndex;
	float currentTime_ = 0.0f;
	float previousTime_ = 0.0f;
	float transitionTime_ = 0.0f;
	float transitionDuration_ = 0.0f;
	float speed_ = 1.0f;
	bool enabled_ = true;
	bool playing_ = false;
	bool looping_ = true;
	AnimationBlendCurve blendCurve_ = AnimationBlendCurve::SmoothStep;
};

std::vector<Animation> LoadAnimationFiles(
	const std::filesystem::path& modelFilePath
);

// CPU読込。クリップが無い場合は空配列、読込失敗の場合は診断も返す。
std::vector<Animation> ReadAnimationFiles(
	const std::filesystem::path& resolvedModelPath, std::string& diagnostic
);

Vector3 CalculateValue(
	const AnimationCurve<Vector3>& curve,
	float time,
	const Vector3& defaultValue
);

Quaternion CalculateValue(
	const AnimationCurve<Quaternion>& curve,
	float time,
	const Quaternion& defaultValue
);

