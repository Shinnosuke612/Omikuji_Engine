// 役割: アニメーションの読書き、キー補間とノードTransform適用を実装する。
#include "Animation.h"
#include "AssimpUnicodeIO.h"
#include "Model.h"
#include "../utility/EditableResourcePath.h"
#include "../utility/Logger.h"
#include "../utility/StringUtility.h"
#include "../externals/nlohmann/json.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <limits>
#include <map>
#include <mutex>
#include <stdexcept>
#include <string_view>
#include <type_traits>
#include <utility>

#include <assimp/Importer.hpp>
#include <assimp/scene.h>

namespace {

template<typename TValue, typename TInterpolator>
TValue CalculateCurveValue(
	const AnimationCurve<TValue>& curve,
	float time,
	const TValue& defaultValue,
	TInterpolator interpolate
) {
	const auto& keyframes = curve.keyframes;
	if (keyframes.empty()) {
		return defaultValue;
	}
	if (keyframes.size() == 1 || time <= keyframes.front().time) {
		return keyframes.front().value;
	}

	const auto next = std::upper_bound(
		keyframes.begin(),
		keyframes.end(),
		time,
		[](float value, const Keyframe<TValue>& keyframe) {
			return value < keyframe.time;
		}
	);
	if (next == keyframes.end()) {
		return keyframes.back().value;
	}

	const Keyframe<TValue>& current = *(next - 1);
	const float duration = next->time - current.time;
	const float t = duration > 0.0f
		? (time - current.time) / duration
		: 0.0f;
	return interpolate(current.value, next->value, t);
}

Vector3 LerpVector3(const Vector3& start, const Vector3& end, float t) {
	t = std::clamp(t, 0.0f, 1.0f);
	return {
		start.x + (end.x - start.x) * t,
		start.y + (end.y - start.y) * t,
		start.z + (end.z - start.z) * t
	};
}

Animation ReadAnimation(const aiAnimation& source, size_t index) {
	Animation animation{};
	animation.name = source.mName.length > 0
		? source.mName.C_Str()
		: "Animation " + std::to_string(index);
	const double ticksPerSecond = source.mTicksPerSecond != 0.0
		? source.mTicksPerSecond
		: 1.0;
	animation.duration = static_cast<float>(
		source.mDuration / ticksPerSecond
	);

	for (uint32_t channelIndex = 0;
		channelIndex < source.mNumChannels;
		++channelIndex) {
		const aiNodeAnim* nodeAnimationAssimp = source.mChannels[channelIndex];
		NodeAnimation& nodeAnimation =
			animation.nodeAnimations[nodeAnimationAssimp->mNodeName.C_Str()];

		nodeAnimation.translate.keyframes.reserve(
			nodeAnimationAssimp->mNumPositionKeys
		);
		for (uint32_t keyIndex = 0;
			keyIndex < nodeAnimationAssimp->mNumPositionKeys;
			++keyIndex) {
			const aiVectorKey& key = nodeAnimationAssimp->mPositionKeys[keyIndex];
			nodeAnimation.translate.keyframes.push_back({
				static_cast<float>(key.mTime / ticksPerSecond),
				{ -key.mValue.x, key.mValue.y, key.mValue.z }
			});
		}

		nodeAnimation.rotate.keyframes.reserve(
			nodeAnimationAssimp->mNumRotationKeys
		);
		for (uint32_t keyIndex = 0;
			keyIndex < nodeAnimationAssimp->mNumRotationKeys;
			++keyIndex) {
			const aiQuatKey& key = nodeAnimationAssimp->mRotationKeys[keyIndex];
			nodeAnimation.rotate.keyframes.push_back({
				static_cast<float>(key.mTime / ticksPerSecond),
				Normalize({
					key.mValue.x,
					-key.mValue.y,
					-key.mValue.z,
					key.mValue.w
				})
			});
		}

		nodeAnimation.scale.keyframes.reserve(
			nodeAnimationAssimp->mNumScalingKeys
		);
		for (uint32_t keyIndex = 0;
			keyIndex < nodeAnimationAssimp->mNumScalingKeys;
			++keyIndex) {
			const aiVectorKey& key = nodeAnimationAssimp->mScalingKeys[keyIndex];
			nodeAnimation.scale.keyframes.push_back({
				static_cast<float>(key.mTime / ticksPerSecond),
				{ key.mValue.x, key.mValue.y, key.mValue.z }
			});
		}
	}

	return animation;
}

} // namespace

namespace BoneClipAsset {
namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;

constexpr char kKind[] = "BoneAnimationClip";
constexpr int kVersion = 1;
static_assert(std::is_nothrow_move_assignable_v<Asset> && std::is_nothrow_move_assignable_v<Animation>);

void Require(bool valid, std::string_view issue) {
	if (!valid) throw std::runtime_error(std::string(issue));
}

bool HasName(const std::string& name) {
	return name.find('\0') == std::string::npos && name.find_first_not_of(" \t\r\n") != std::string::npos &&
		name.size() <= static_cast<size_t>((std::numeric_limits<int>::max)()) &&
		MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(), static_cast<int>(name.size()), nullptr, 0) > 0;
}

bool SamePathPart(const fs::path& left, const fs::path& right) {
	return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_EQUAL;
}

bool IsDeviceName(std::wstring_view component) {
	const auto stem = component.substr(0, component.find(L'.'));
	const auto is = [stem](std::wstring_view device) {
		return CompareStringOrdinal(stem.data(), static_cast<int>(stem.size()),
			device.data(), static_cast<int>(device.size()), TRUE) == CSTR_EQUAL;
	};
	if (is(L"CON") || is(L"PRN") || is(L"AUX") || is(L"NUL") || is(L"CONIN$") || is(L"CONOUT$")) return true;
	if (stem.size() != 4 || std::wstring_view(L"123456789\u00b9\u00b2\u00b3").find(stem.back()) == std::wstring_view::npos) return false;
	return CompareStringOrdinal(stem.data(), 3, L"COM", 3, TRUE) == CSTR_EQUAL ||
		CompareStringOrdinal(stem.data(), 3, L"LPT", 3, TRUE) == CSTR_EQUAL;
}

fs::path ResourcePath(const std::string& value, bool allowResourceRelative) {
	Require(HasName(value) && value.find(':') == std::string::npos, "Invalid resource path.");
	auto path = StringUtility::ToPath(value);
	Require(!path.empty() && !path.has_root_path(), "A relative resource path is required.");
	for (const auto& part : path) {
		const auto& name = part.native();
		Require(!name.empty() && part != L".." && (part == L"." ||
			(name.back() != L'.' && name.back() != L' ' && !IsDeviceName(name))), "Invalid resource path component.");
	}
	path = path.lexically_normal();
	if (!SamePathPart(*path.begin(), L"resources")) {
		Require(allowResourceRelative, "The clip must be under resources/.");
		path = fs::path(L"resources") / path;
	}
	Require(path.has_filename() && path.filename() != L"." && !SamePathPart(path, L"resources"),
		"A resource file name is required.");
	// Windowsの大文字小文字の違いを吸収しても、保存する先頭は共通のresources表記にする。
	fs::path canonicalPrefix(L"resources");
	auto component = path.begin();
	for (++component; component != path.end(); ++component) canonicalPrefix /= *component;
	return canonicalPrefix;
}

void RequireUnredirectedFile(const fs::path& path) {
	const DWORD attributes = GetFileAttributesW(path.c_str());
	if (attributes == INVALID_FILE_ATTRIBUTES) {
		const DWORD error = GetLastError();
		Require(error == ERROR_FILE_NOT_FOUND || error == ERROR_PATH_NOT_FOUND, "Cannot access the clip file.");
		return;
	}
	Require((attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == 0,
		"The clip and its sidecar files must be regular files.");
}

fs::path ResolveClipPath(const fs::path& logical, bool forSave = false) {
	Require(SamePathPart(logical.extension(), L".json"), "The clip must be a JSON file.");
	const auto resolve = forSave ? EditableResourcePath::ResolveForSave : EditableResourcePath::Resolve;
	const auto path = resolve(logical);
	Require(!path.empty(), "Project resource location is unavailable.");
	const auto root = fs::weakly_canonical(resolve(fs::path(L"resources")));
	const auto target = fs::weakly_canonical(path.parent_path());
	auto child = target.begin();
	for (const auto& parent : root) {
		Require(child != target.end() && SamePathPart(parent, *child), "The clip directory escapes resources/.");
		++child;
	}
	RequireUnredirectedFile(path);
	return path;
}

bool Finite(const Vector3& v) {
	return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

double RotationLength(const Quaternion& q) {
	return std::hypot(std::hypot(double(q.x), double(q.y)), std::hypot(double(q.z), double(q.w)));
}

template<class T, class Check>
void ValidateCurve(const AnimationCurve<T>& curve, float duration, const std::string& field, Check check) {
	float previous = -1.0f;
	for (const auto& key : curve.keyframes) {
		if (!std::isfinite(key.time) || key.time < 0.0f || key.time > duration || key.time <= previous)
			throw std::runtime_error("Invalid, duplicate or unordered key time: " + field);
		if (!check(key.value)) throw std::runtime_error("Invalid key value: " + field);
		previous = key.time;
	}
}

void CountTargetNames(const Model::Node& node, std::unordered_map<std::string, size_t>& counts) {
	if (auto it = counts.find(node.name); it != counts.end()) ++it->second;
	for (const auto& child : node.children) CountTargetNames(child, counts);
}

double ReadNumber(const Json& value) {
	Require(value.is_number(), "A numeric key component is required.");
	const auto number = value.get<double>();
	Require(std::isfinite(number) && std::abs(number) <= (std::numeric_limits<float>::max)(), "Key value is outside the finite float range.");
	return number;
}

template<class T, size_t N>
AnimationCurve<T> ReadCurve(const Json& track, const char* field, double duration) {
	AnimationCurve<T> curve;
	const auto keys = track.find(field);
	if (keys == track.end()) return curve;
	Require(keys->is_array(), "A key array is required: " + std::string(field));
	curve.keyframes.reserve(keys->size());
	for (const auto& key : *keys) {
		const auto time = ReadNumber(key.at("time"));
		Require(time >= 0.0 && time <= duration, "Key time is outside the clip duration.");
		const auto& value = key.at("value");
		Require(value.is_array() && value.size() == N, "Incorrect key component count: " + std::string(field));
		T decoded{};
		decoded.x = static_cast<float>(ReadNumber(value[0]));
		decoded.y = static_cast<float>(ReadNumber(value[1]));
		decoded.z = static_cast<float>(ReadNumber(value[2]));
		if constexpr (N == 4) decoded.w = float(ReadNumber(value[3]));
		curve.keyframes.push_back({float(time), decoded});
	}
	return curve;
}

bool HasClipHeader(const Json& root) {
	return root.is_object() && root.contains("kind") && root.at("kind") == kKind &&
		root.contains("version") && root.at("version").is_number_integer() && root.at("version") == kVersion;
}

Asset Decode(const Json& root) {
	Require(HasClipHeader(root), "Unknown bone clip format or version.");
	Asset asset;
	asset.modelPath = root.at("modelPath").get<std::string>();
	asset.clip.name = root.at("name").get<std::string>();
	const double duration = ReadNumber(root.at("duration"));
	asset.clip.duration = float(duration);
	const auto& tracks = root.at("tracks");
	Require(tracks.is_array(), "The clip must have a bone track array.");
	for (const auto& track : tracks) {
		const auto bone = track.at("bone").get<std::string>();
		const auto [it, inserted] = asset.clip.nodeAnimations.try_emplace(bone);
		Require(inserted, "Duplicate bone track: " + bone);
		it->second.translate = ReadCurve<Vector3, 3>(track, "translate", duration);
		it->second.rotate = ReadCurve<Quaternion, 4>(track, "rotate", duration);
		it->second.scale = ReadCurve<Vector3, 3>(track, "scale", duration);
	}
	return asset;
}

template<class T>
Json WriteCurve(const AnimationCurve<T>& curve) {
	auto keys = Json::array();
	for (const auto& key : curve.keyframes) {
		auto value = Json::array({key.value.x, key.value.y, key.value.z});
		if constexpr (requires { key.value.w; }) value.push_back(key.value.w);
		keys.push_back({{"time", key.time}, {"value", std::move(value)}});
	}
	return keys;
}

Json Encode(const Asset& asset) {
	auto tracks = Json::array();
	// 同じ素材を再保存しても、unordered_mapの巡回順で差分が出ないようにする。
	std::map<std::string, const NodeAnimation*> ordered;
	for (const auto& [bone, keys] : asset.clip.nodeAnimations) ordered.emplace(bone, &keys);
	for (const auto& [bone, keys] : ordered) {
		tracks.push_back({{"bone", bone}, {"translate", WriteCurve(keys->translate)},
			{"rotate", WriteCurve(keys->rotate)}, {"scale", WriteCurve(keys->scale)}});
	}
	return {{"kind", kKind}, {"version", kVersion},
		{"modelPath", StringUtility::ToUtf8(ResourcePath(asset.modelPath, true))},
		{"name", asset.clip.name}, {"duration", asset.clip.duration}, {"tracks", std::move(tracks)}};
}
} // namespace

bool Validate(const Asset& asset, const std::string& modelPath, const Model& model, std::string& diagnostic) {
	diagnostic.clear();
	try {
		Require(model.HasSkinning(), "The target model does not have skinning.");
		Require(SamePathPart(ResourcePath(asset.modelPath, true), ResourcePath(modelPath, true)), "The clip targets a different model.");
		const auto& clip = asset.clip;
		Require(HasName(clip.name), "A clip name is required.");
		Require(std::isfinite(clip.duration) && clip.duration > 0.0f && !clip.nodeAnimations.empty(),
			"The clip needs a positive finite duration and at least one bone track.");
		std::unordered_map<std::string, size_t> targetCounts;
		for (const auto& [bone, keys] : clip.nodeAnimations) targetCounts.emplace(bone, 0);
		// Skeleton::jointMapだけでは、同名ノードが何個あったか区別できない。
		CountTargetNames(model.GetRootNode(), targetCounts);
		for (const auto& [bone, keys] : clip.nodeAnimations) {
			Require(HasName(bone) && targetCounts.at(bone) == 1, "Unknown or ambiguous bone: " + bone);
			Require(!keys.translate.keyframes.empty() || !keys.rotate.keyframes.empty() || !keys.scale.keyframes.empty(),
				"The bone track has no keys: " + bone);
			ValidateCurve(keys.translate, clip.duration, bone + ".translate", Finite);
			ValidateCurve(keys.rotate, clip.duration, bone + ".rotate", [](const Quaternion& q) {
				const double length = RotationLength(q);
				return std::isfinite(length) && length > 0.0;
			});
			ValidateCurve(keys.scale, clip.duration, bone + ".scale", Finite);
		}
		return true;
	} catch (const std::exception& error) {
		diagnostic = error.what();
		return false;
	}
}

bool Load(const std::string& filePath, const std::string& modelPath, const Model& model,
	Asset& out, std::string& diagnostic) {
	diagnostic.clear();
	try {
		std::string text;
		Require(EditableResourcePath::ReadTextFile(ResolveClipPath(ResourcePath(filePath, false)), text), "Cannot read the bone clip.");
		auto asset = Decode(Json::parse(text));
		if (!Validate(asset, modelPath, model, diagnostic)) return false;
		out = std::move(asset);
		return true;
	} catch (const std::exception& error) {
		diagnostic = error.what();
		return false;
	}
}

bool Save(const std::string& filePath, const Asset& asset, const std::string& modelPath,
	const Model& model, std::string& diagnostic) {
	if (!Validate(asset, modelPath, model, diagnostic)) return false;
	try {
		const auto logical = ResourcePath(filePath, false);
		const auto bytes = Encode(asset).dump(2) + '\n';
		// 既存の共通Writerが使う同名tmpと、安全な置換先の確認を同時実行させない。
		static std::mutex writer;
		const std::lock_guard lock(writer);
		const auto target = ResolveClipPath(logical, true);
		if (fs::exists(target)) {
			std::string previous;
		Require(EditableResourcePath::ReadTextFile(target, previous), "Cannot read the existing clip before replacing it.");
		const auto existing = Json::parse(previous);
		Require(HasClipHeader(existing), "The destination is not a supported bone clip.");
		Require(SamePathPart(ResourcePath(existing.at("modelPath").get<std::string>(), true), ResourcePath(modelPath, true)),
			"The destination clip belongs to a different model.");
		}
		auto temporary = target;
		temporary += L".tmp";
		RequireUnredirectedFile(temporary);
		Require(!fs::exists(temporary), "The clip temporary file is already in use.");
		const auto backup = EditableResourcePath::BackupPath(target);
		RequireUnredirectedFile(backup);
		Require(!fs::exists(backup) || fs::hard_link_count(backup) == 1, "The clip backup is shared with another path.");
		Require(EditableResourcePath::WriteTextAtomically(logical, bytes), "Cannot replace the bone clip file.");
		return true;
	} catch (const std::exception& error) {
		diagnostic = error.what();
		return false;
	}
}

bool ToAnimation(const Asset& asset, const std::string& modelPath, const Model& model,
	Animation& out, std::string& diagnostic) {
	if (!Validate(asset, modelPath, model, diagnostic)) return false;
	try {
		auto animation = asset.clip;
		for (auto& [bone, keys] : animation.nodeAnimations) {
			for (auto& key : keys.rotate.keyframes) {
				const auto q = key.value;
				const double length = RotationLength(q);
				// floatで長さを求めると、ごく小さい／大きい有限入力がゼロ／無限に丸められる。
				key.value = {float(q.x / length), float(q.y / length), float(q.z / length), float(q.w / length)};
			}
		}
		out = std::move(animation);
		return true;
	} catch (const std::exception& error) {
		diagnostic = error.what();
		return false;
	}
}
bool LoadForAnimator(const std::string& filePath, const std::string& modelPath, const Model& model,
	const std::vector<std::string>& externalNames, Animation& out, std::string& diagnostic) {
	Asset candidate;
	if (!Load(filePath, modelPath, model, candidate, diagnostic)) return false;
	const auto& name = candidate.clip.name;
	const auto& builtIn = model.GetAnimations();
	if (std::any_of(builtIn.begin(), builtIn.end(), [&](const Animation& clip) { return clip.name == name; }) ||
		std::find(externalNames.begin(), externalNames.end(), name) != externalNames.end()) {
		diagnostic = "The Animator already has a clip named " + name + ".";
		return false;
	}
	return ToAnimation(candidate, modelPath, model, out, diagnostic);
}
} // namespace BoneClipAsset

std::vector<Animation> ReadAnimationFiles(
	const std::filesystem::path& requestedModelFilePath, std::string& diagnostic
) {
	diagnostic.clear();
	std::vector<Animation> animations;
	Assimp::Importer importer;
	const std::filesystem::path modelFilePath =
		requestedModelFilePath.lexically_normal();
	const std::string filePath = StringUtility::ToUtf8(modelFilePath);
	importer.SetIOHandler(new AssimpUnicodeIOSystem(modelFilePath.parent_path()));
	const aiScene* scene = importer.ReadFile(filePath.c_str(), 0);
	if (!scene) {
		diagnostic = "Failed to load model animations: " + filePath +
			"\nAssimp: " + importer.GetErrorString() + "\n";
		return animations;
	}
	if (scene->mNumAnimations == 0) {
		return animations;
	}

	animations.reserve(scene->mNumAnimations);
	for (uint32_t index = 0; index < scene->mNumAnimations; ++index) {
		Animation animation = ReadAnimation(*scene->mAnimations[index], index);
		if (animation.IsValid()) {
			animations.push_back(std::move(animation));
		}
	}
	return animations;
}

std::vector<Animation> LoadAnimationFiles(const std::filesystem::path& modelFilePath) {
	std::string diagnostic;
	auto animations = ReadAnimationFiles(modelFilePath, diagnostic);
	if (!diagnostic.empty()) Logger::Log(diagnostic);
	return animations;
}

void AnimationPlayer::SetAnimations(
	const std::vector<Animation>* animations, std::vector<Animation> appended
) {
	animations_ = animations;
	appended_ = std::move(appended);
	ClearSelection();
	hasPlayableClip_ = false;
	for (size_t i = 0; i < GetClipCount(); ++i) {
		if (GetClip(i)->IsValid()) {
			currentClipIndex_ = i;
			hasPlayableClip_ = true;
			break;
		}
	}
}

size_t AnimationPlayer::GetClipCount() const {
	return (animations_ ? animations_->size() : 0) + appended_.size();
}

const Animation* AnimationPlayer::GetClip(size_t index) const {
	const size_t builtIn = animations_ ? animations_->size() : 0;
	if (index < builtIn) return &(*animations_)[index];
	const size_t external = index - builtIn;
	return external < appended_.size() ? &appended_[external] : nullptr;
}

void AnimationPlayer::ClearSelection() {
	currentClipIndex_ = kInvalidClipIndex;
	Reset();
}

bool AnimationPlayer::Play(
	size_t clipIndex,
	float transitionDuration,
	bool restart
) {
	const Animation* clip = GetClip(clipIndex);
	if (!clip || !clip->IsValid()) {
		return false;
	}

	if (clipIndex == currentClipIndex_) {
		if (restart) {
			currentTime_ = 0.0f;
		}
		previousClipIndex_ = kInvalidClipIndex;
		transitionTime_ = 0.0f;
		transitionDuration_ = 0.0f;
		playing_ = true;
		return true;
	}

	const bool canTransition = GetCurrentAnimation() != nullptr &&
		transitionDuration > 0.0f;
	previousClipIndex_ = canTransition
		? currentClipIndex_
		: kInvalidClipIndex;
	previousTime_ = currentTime_;
	currentClipIndex_ = clipIndex;
	currentTime_ = 0.0f;
	transitionTime_ = 0.0f;
	transitionDuration_ = canTransition
		? transitionDuration
		: 0.0f;
	playing_ = true;
	return true;
}

void AnimationPlayer::Reset() {
	currentTime_ = 0.0f;
	previousTime_ = 0.0f;
	transitionTime_ = 0.0f;
	transitionDuration_ = 0.0f;
	previousClipIndex_ = kInvalidClipIndex;
	playing_ = false;
}

void AnimationPlayer::Update(float deltaTime) {
	if (!enabled_ || !playing_ || deltaTime <= 0.0f) {
		return;
	}

	const Animation* current = GetCurrentAnimation();
	if (!current) {
		playing_ = false;
		return;
	}

	AdvanceTime(currentTime_, *current, deltaTime * speed_);
	if (const Animation* previous = GetPreviousAnimation()) {
		AdvanceTime(previousTime_, *previous, deltaTime * speed_);
		transitionTime_ += deltaTime;
		if (transitionTime_ >= transitionDuration_) {
			previousClipIndex_ = kInvalidClipIndex;
			transitionTime_ = transitionDuration_;
		}
	}

	if (
		!looping_ &&
		(
			(speed_ >= 0.0f && currentTime_ >= current->duration) ||
			(speed_ < 0.0f && currentTime_ <= 0.0f)
		)
	) {
		playing_ = false;
	}
}

void AnimationPlayer::SetTime(float time) {
	const Animation* animation = GetCurrentAnimation();
	currentTime_ = animation
		? std::clamp(time, 0.0f, animation->duration)
		: 0.0f;
	previousClipIndex_ = kInvalidClipIndex;
	transitionTime_ = 0.0f;
	transitionDuration_ = 0.0f;
}

bool AnimationPlayer::HasAnimations() const {
	return hasPlayableClip_;
}

bool AnimationPlayer::IsTransitioning() const {
	return GetPreviousAnimation() != nullptr &&
		transitionDuration_ > 0.0f &&
		transitionTime_ < transitionDuration_;
}

float AnimationPlayer::GetDuration() const {
	const Animation* animation = GetCurrentAnimation();
	return animation ? animation->duration : 0.0f;
}

float AnimationPlayer::GetBlendWeight() const {
	if (!IsTransitioning()) {
		return 1.0f;
	}
	float value = std::clamp(
		transitionTime_ / transitionDuration_,
		0.0f,
		1.0f
	);
	if (blendCurve_ == AnimationBlendCurve::SmoothStep) {
		value = value * value * (3.0f - 2.0f * value);
	}
	return value;
}

const Animation* AnimationPlayer::GetCurrentAnimation() const {
	const auto* clip = GetClip(currentClipIndex_);
	return clip && clip->IsValid() ? clip : nullptr;
}

const Animation* AnimationPlayer::GetPreviousAnimation() const {
	const auto* clip = GetClip(previousClipIndex_);
	return clip && clip->IsValid() ? clip : nullptr;
}

void AnimationPlayer::AdvanceTime(
	float& time,
	const Animation& animation,
	float deltaTime
) {
	if (animation.duration <= 0.0f) {
		time = 0.0f;
		return;
	}
	time += deltaTime;
	if (looping_) {
		time = std::fmod(time, animation.duration);
		if (time < 0.0f) {
			time += animation.duration;
		}
	} else {
		time = std::clamp(time, 0.0f, animation.duration);
	}
}

Vector3 CalculateValue(
	const AnimationCurve<Vector3>& curve,
	float time,
	const Vector3& defaultValue
) {
	return CalculateCurveValue(
		curve,
		time,
		defaultValue,
		[](const Vector3& start, const Vector3& end, float t) {
			return LerpVector3(start, end, t);
		}
	);
}

Quaternion CalculateValue(
	const AnimationCurve<Quaternion>& curve,
	float time,
	const Quaternion& defaultValue
) {
	return CalculateCurveValue(
		curve,
		time,
		defaultValue,
		[](const Quaternion& start, const Quaternion& end, float t) {
			return Slerp(start, end, t);
		}
	);
}

