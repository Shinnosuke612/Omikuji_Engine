// 役割: シーンの CameraPath から再生用の経路を作り、進行に応じた姿勢をカメラに適用する。
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "../math/Transform.h"

class Camera;
class SceneDocument;
struct SceneComponent;
struct SceneEntity;

// 経路点と再生状態を所有する。シーンとカメラは各呼び出しの間だけ参照する。
class CameraPathRuntime {
public:
	// シーンから採取したワールド姿勢と、次の点までの区間設定。durationToNext の単位は秒。
	struct PointSample {
		Transform transform{};
		float durationToNext = 1.0f;
		std::string easingToNext = "SmoothStep";
		uint64_t entityId = 0;
	};

	// pathEntity の直下にある有効な CameraPathPoint を文書順で採取し、現在のカメラ姿勢を開始・復帰の基準として記録する。
	// 点がなければ停止状態になる。既存の再生を置き換え、最初の姿勢は更新時に反映する。
	void Play(
		const SceneDocument& document,
		const SceneEntity& pathEntity,
		const SceneComponent& pathComponent,
		const Camera& currentCamera
	);
	// 再生を中断し、点・姿勢の有効状態・完了通知をクリアする。カメラ姿勢はその場に残る。
	void Stop();
	// 進入・経路・復帰のいずれかを進行中なら true。評価済み姿勢の有無は HasCurrentTransform で判定する。
	bool IsPlaying() const { return phase_ != Phase::Finished; }
	// 通常更新で自然完了したときの通知を一度だけ取得する。自然完了を検知するには Update の直後にこの関数を呼ぶ。
	bool ConsumeFinishedThisFrame() {
		const bool finished = finishedThisFrame_;
		finishedThisFrame_ = false;
		return finished;
	}

	// 経過秒で進み、評価した位置・回転を適用してカメラの行列を更新する。適用時に Orbit は解除する。
	// 一度に処理するのは現在の段階だけで、段階を越えた余り時間は持ち越さない。
	void Update(float deltaTime, Camera& camera);
	// 死亡演出で縮小済みの経過秒を使い、開始済みの経路を進める。同じカメラ反映を行い、余り時間は次段階に渡す。
	// 経過秒が非有限または 0 以下なら状態を保持する。通常の完了通知は発行しない。
	void UpdateDeathContinuation(float worldDelta, Camera& camera);

	// 採取した経路点への参照。Play と Stop の前に取得した要素参照は使い回さない。
	const std::vector<PointSample>& GetPoints() const { return points_; }
	// 最後に評価したワールド姿勢への参照。HasCurrentTransform が true のときに読む。
	const Transform& GetCurrentTransform() const { return currentTransform_; }
	// 更新で姿勢を適用すると true になり、自然完了後も次の Play または Stop まで有効。
	bool HasCurrentTransform() const { return hasCurrentTransform_; }

private:
	enum class Phase {
		Enter,
		Path,
		Exit,
		Finished
	};

	void ApplyTransform(Camera& camera, const Transform& transform);
	Transform EvaluatePath(float elapsed) const;
	float GetPathDuration() const;

	Phase phase_ = Phase::Finished;
	float elapsed_ = 0.0f;
	float pathElapsed_ = 0.0f;
	Transform startTransform_{};
	Transform returnTransform_{};
	Transform currentTransform_{};
	bool hasCurrentTransform_ = false;
	float enterDuration_ = 0.5f;
	float exitDuration_ = 0.5f;
	std::string enterEasing_ = "SmoothStep";
	std::string exitEasing_ = "SmoothStep";
	bool returnToPreviousCamera_ = true;
	std::string interpolation_ = "Linear";
	std::vector<PointSample> points_;
	bool finishedThisFrame_ = false;
};
