// 役割: パーティクルエフェクトJSONの読み書きと既定値補完を実装する。
#include "ParticleEffectResource.h"

#include <algorithm>
#include <cmath>
#include <cwchar>
#include <exception>
#include <fstream>
#include <iomanip>
#include <limits>
#include <sstream>
#include <stdexcept>
#include <string_view>

#include <DirectXTex.h>
#include "../2d/TextureFormat.h"
#include "../externals/nlohmann/json.hpp"
#include "../utility/EditableResourcePath.h"
#include "../utility/StringUtility.h"

using json = nlohmann::json;

namespace {

constexpr float kMinEmitterFrequency = 1.0f / 60.0f;

float NormalizeEmitterFrequency(float frequency) {
	return frequency > 0.0f ? frequency : kMinEmitterFrequency;
}

json ToJson(const Vector3& v) {
	return json::array({ v.x, v.y, v.z });
}

json ToJson(const Vector4& v) {
	return json::array({ v.x, v.y, v.z, v.w });
}

Vector3 ReadVector3(const json& j, const Vector3& defaultValue) {
	if (!j.is_array() || j.size() < 3) {
		return defaultValue;
	}

	return {
		j.at(0).get<float>(),
		j.at(1).get<float>(),
		j.at(2).get<float>()
	};
}

Vector4 ReadVector4(const json& j, const Vector4& defaultValue) {
	if (!j.is_array() || j.size() < 4) {
		return defaultValue;
	}

	return {
		j.at(0).get<float>(),
		j.at(1).get<float>(),
		j.at(2).get<float>(),
		j.at(3).get<float>()
	};
}

std::string ToString(ParticleCommon::BlendMode mode) {
	switch (mode) {
	case ParticleCommon::BlendMode::kBlendModeNone: return "None";
	case ParticleCommon::BlendMode::kBlendModeNormal: return "Normal";
	case ParticleCommon::BlendMode::kBlendModeAdd: return "Add";
	case ParticleCommon::BlendMode::kBlendModeSubtract: return "Subtract";
	case ParticleCommon::BlendMode::kBlendModeMultiply: return "Multiply";
	case ParticleCommon::BlendMode::kBlendModeScreen: return "Screen";
	default: return "Add";
	}
}

ParticleCommon::BlendMode ToBlendMode(const std::string& text) {
	if (text == "None") return ParticleCommon::BlendMode::kBlendModeNone;
	if (text == "Normal") return ParticleCommon::BlendMode::kBlendModeNormal;
	if (text == "Add") return ParticleCommon::BlendMode::kBlendModeAdd;
	if (text == "Subtract") return ParticleCommon::BlendMode::kBlendModeSubtract;
	if (text == "Multiply") return ParticleCommon::BlendMode::kBlendModeMultiply;
	if (text == "Screen") return ParticleCommon::BlendMode::kBlendModeScreen;

	return ParticleCommon::BlendMode::kBlendModeAdd;
}

std::string ToString(ParticleSimulationType type) {
	switch (type) {
	case ParticleSimulationType::kGPU: return "GPU";
	case ParticleSimulationType::kCPU:
	default:
		return "CPU";
	}
}

ParticleSimulationType ToSimulationType(const std::string& text) {
	if (text == "GPU" || text == "Gpu" || text == "gpu") {
		return ParticleSimulationType::kGPU;
	}
	return ParticleSimulationType::kCPU;
}

std::string ToString(ParticleManager::ColorChangeMode mode) {
	switch (mode) {
	case ParticleManager::ColorChangeMode::kConstant: return "Constant";
	case ParticleManager::ColorChangeMode::kOverLife: return "OverLife";
	case ParticleManager::ColorChangeMode::kRandomLoop: return "RandomLoop";
	default: return "Constant";
	}
}

ParticleManager::ColorChangeMode ToColorChangeMode(const std::string& text) {
	if (text == "Constant") return ParticleManager::ColorChangeMode::kConstant;
	if (text == "OverLife") return ParticleManager::ColorChangeMode::kOverLife;
	if (text == "RandomLoop") return ParticleManager::ColorChangeMode::kRandomLoop;

	return ParticleManager::ColorChangeMode::kConstant;
}

std::string ToString(ParticleManager::MovementMode mode) {
	switch (mode) {
	case ParticleManager::MovementMode::kLinear: return "Linear";
	case ParticleManager::MovementMode::kVortexInward: return "VortexInward";
	default: return "Linear";
	}
}

ParticleManager::MovementMode ToMovementMode(const std::string& text) {
	if (text == "Linear") return ParticleManager::MovementMode::kLinear;
	if (text == "VortexInward") return ParticleManager::MovementMode::kVortexInward;

	return ParticleManager::MovementMode::kLinear;
}

std::string ToString(ParticleManager::VortexAxis axis) {
	switch (axis) {
	case ParticleManager::VortexAxis::kX: return "X";
	case ParticleManager::VortexAxis::kY: return "Y";
	case ParticleManager::VortexAxis::kZ: return "Z";
	default: return "Y";
	}
}

ParticleManager::VortexAxis ToVortexAxis(const std::string& text) {
	if (text == "X") return ParticleManager::VortexAxis::kX;
	if (text == "Y") return ParticleManager::VortexAxis::kY;
	if (text == "Z") return ParticleManager::VortexAxis::kZ;

	return ParticleManager::VortexAxis::kY;
}

void CollapseMaxToMin(float& minValue, float& maxValue) {
	if (maxValue < minValue) {
		maxValue = minValue;
	}
}

std::string ToString(ParticleManager::ParticleAlignmentAxis axis) {
	switch (axis) {
	case ParticleManager::ParticleAlignmentAxis::kX: return "X";
	case ParticleManager::ParticleAlignmentAxis::kY: return "Y";
	case ParticleManager::ParticleAlignmentAxis::kZ: return "Z";
	}

	return "Y";
}

ParticleManager::ParticleAlignmentAxis ToParticleAlignmentAxis(const std::string& text) {
	if (text == "X") return ParticleManager::ParticleAlignmentAxis::kX;
	if (text == "Y") return ParticleManager::ParticleAlignmentAxis::kY;
	if (text == "Z") return ParticleManager::ParticleAlignmentAxis::kZ;

	return ParticleManager::ParticleAlignmentAxis::kY;
}

std::string ToString(ParticleManager::BillboardMode mode) {
	switch (mode) {
	case ParticleManager::BillboardMode::kNone: return "None";
	case ParticleManager::BillboardMode::kBillboard: return "Billboard";
	default: return "Billboard";
	}
}

ParticleManager::BillboardMode ToBillboardMode(const std::string& text) {
	if (text == "None") return ParticleManager::BillboardMode::kNone;
	if (text == "Billboard") return ParticleManager::BillboardMode::kBillboard;

	return ParticleManager::BillboardMode::kBillboard;
}

std::string ToString(ParticleManager::PrimitiveType type) {
	switch (type) {
	case ParticleManager::PrimitiveType::kRing: return "Ring";
	case ParticleManager::PrimitiveType::kCylinder: return "Cylinder";
	case ParticleManager::PrimitiveType::kRandomPolygon: return "RandomPolygon";
	default: return "Plane";
	}
}

ParticleManager::PrimitiveType ToPrimitiveType(const std::string& text) {
	if (text == "Ring") return ParticleManager::PrimitiveType::kRing;
	if (text == "Cylinder") return ParticleManager::PrimitiveType::kCylinder;
	if (text == "RandomPolygon") return ParticleManager::PrimitiveType::kRandomPolygon;
	return ParticleManager::PrimitiveType::kPlane;
}

std::string ToString(ParticleManager::RingUvMode mode) {
	return mode == ParticleManager::RingUvMode::kVertical ? "Vertical" : "Horizontal";
}

ParticleManager::RingUvMode ToRingUvMode(const std::string& text) {
	return text == "Vertical"
		? ParticleManager::RingUvMode::kVertical
		: ParticleManager::RingUvMode::kHorizontal;
}

std::string ToString(ParticleCommon::CullMode mode) {
	switch (mode) {
	case ParticleCommon::CullMode::kBack: return "Back";
	case ParticleCommon::CullMode::kFront: return "Front";
	default: return "None";
	}
}

ParticleCommon::CullMode ToCullMode(const std::string& text) {
	if (text == "Back") return ParticleCommon::CullMode::kBack;
	if (text == "Front") return ParticleCommon::CullMode::kFront;
	return ParticleCommon::CullMode::kNone;
}

// nullの頂点は共通スライダーに追従する。三角形と四角形の設定は個別に保存する。
template<size_t N>
json WritePolygonRanges(const std::array<std::optional<Vector2>, N>& ranges) {
	json entries = json::array();
	for (const auto& range : ranges) {
		entries.push_back(range ? json::array({range->x, range->y}) : json(nullptr));
	}
	return entries;
}

template<size_t N>
void ReadPolygonRanges(const json& entries, std::array<std::optional<Vector2>, N>& ranges) {
	if (!entries.is_array()) return;
	using Polygon = ParticleManager::RandomPolygonDesc;
	for (size_t i = 0; i < (std::min)(N, entries.size()); ++i) {
		const auto& pair = entries[i];
		if (!pair.is_array() || pair.size() != 2 || !pair[0].is_number() || !pair[1].is_number()) continue;
		const float lo = std::clamp(pair[0].get<float>(), Polygon::minRadius, Polygon::maxRadius);
		ranges[i] = Vector2{lo, std::clamp(pair[1].get<float>(), lo, Polygon::maxRadius)};
	}
}

void WriteRender(json& j, const ParticleManager::ParticleRenderDesc& render) {
	j = {
		{ "billboardMode", ToString(render.billboardMode) },
		{ "primitiveType", ToString(render.primitiveType) },
		{ "flipU", render.flipU },
		{ "flipV", render.flipV },
		{ "alphaCutoff", render.alphaCutoff },
		{ "emissiveIntensity", render.emissiveIntensity },
		{ "cullMode", ToString(render.cullMode) },
		{ "depthTest", render.depthTest },
		{ "depthWrite", render.depthWrite },
		{ "uvScrollSpeed", json::array({
			render.uvScrollSpeed.x,
			render.uvScrollSpeed.y
		}) },
		{ "ring", {
			{ "divisions", render.ring.divisions },
			{ "outerRadius", render.ring.outerRadius },
			{ "innerRadius", render.ring.innerRadius },
			{ "startAngle", render.ring.startAngle },
			{ "endAngle", render.ring.endAngle },
			{ "outerColor", ToJson(render.ring.outerColor) },
			{ "innerColor", ToJson(render.ring.innerColor) },
			{ "uvMode", ToString(render.ring.uvMode) }
		} },
		{ "cylinder", {
			{ "divisions", render.cylinder.divisions },
			{ "topRadius", render.cylinder.topRadius },
			{ "bottomRadius", render.cylinder.bottomRadius },
			{ "height", render.cylinder.height },
			{ "startAngle", render.cylinder.startAngle },
			{ "endAngle", render.cylinder.endAngle },
			{ "topColor", ToJson(render.cylinder.topColor) },
			{ "bottomColor", ToJson(render.cylinder.bottomColor) },
			{ "uvMode", ToString(render.cylinder.uvMode) }
		} }
	};
	const auto& polygon = render.polygon;
	const ParticleManager::RandomPolygonDesc defaults{};
	const auto customized = [](const auto& range) { return range.has_value(); };
	if (render.primitiveType == ParticleManager::PrimitiveType::kRandomPolygon ||
		polygon.triangleRatio != defaults.triangleRatio || polygon.variation != defaults.variation ||
		std::any_of(polygon.triangleRanges.begin(), polygon.triangleRanges.end(), customized) ||
		std::any_of(polygon.quadRanges.begin(), polygon.quadRanges.end(), customized)) {
		j["randomPolygon"] = {
			{"triangleRatio", polygon.triangleRatio}, {"variation", polygon.variation},
			{"triangleRanges", WritePolygonRanges(polygon.triangleRanges)}, {"quadRanges", WritePolygonRanges(polygon.quadRanges)}
		};
	}
}

void ReadRender(const json& j, ParticleManager::ParticleRenderDesc& render) {
	render.billboardMode =
		ToBillboardMode(j.value("billboardMode", ToString(render.billboardMode)));
	render.primitiveType =
		ToPrimitiveType(j.value("primitiveType", ToString(render.primitiveType)));
	if (auto it = j.find("randomPolygon"); it != j.end() && it->is_object()) {
		auto& polygon = render.polygon;
		polygon.triangleRatio = std::clamp(it->value("triangleRatio", polygon.triangleRatio), 0.0f, 1.0f);
		polygon.variation = std::clamp(it->value("variation", polygon.variation), 0.0f, 1.0f);
		if (it->contains("triangleRanges")) ReadPolygonRanges(it->at("triangleRanges"), polygon.triangleRanges);
		if (it->contains("quadRanges")) ReadPolygonRanges(it->at("quadRanges"), polygon.quadRanges);
	}
	render.flipU = j.value("flipU", render.flipU);
	render.flipV = j.value("flipV", render.flipV);
	render.alphaCutoff =
		std::clamp(j.value("alphaCutoff", render.alphaCutoff), 0.0f, 1.0f);
	render.emissiveIntensity =
		(std::max)(0.0f, j.value("emissiveIntensity", render.emissiveIntensity));
	render.cullMode = ToCullMode(j.value("cullMode", ToString(render.cullMode)));
	render.depthTest = j.value("depthTest", render.depthTest);
	render.depthWrite = j.value("depthWrite", render.depthWrite);

	if (j.contains("uvScrollSpeed")) {
		const json& uvScroll = j.at("uvScrollSpeed");
		if (uvScroll.is_array() && uvScroll.size() >= 2) {
			render.uvScrollSpeed = {
				uvScroll.at(0).get<float>(),
				uvScroll.at(1).get<float>()
			};
		}
	}

	if (j.contains("ring")) {
		const json& ring = j.at("ring");
		render.ring.divisions =
			std::clamp(ring.value("divisions", render.ring.divisions), 3u, 256u);
		render.ring.outerRadius =
			(std::max)(ring.value("outerRadius", render.ring.outerRadius), 0.001f);
		render.ring.innerRadius = std::clamp(
			ring.value("innerRadius", render.ring.innerRadius),
			0.0f,
			render.ring.outerRadius
		);
		render.ring.startAngle = ring.value("startAngle", render.ring.startAngle);
		render.ring.endAngle = ring.value("endAngle", render.ring.endAngle);

		if (ring.contains("outerColor")) {
			render.ring.outerColor =
				ReadVector4(ring.at("outerColor"), render.ring.outerColor);
		}
		if (ring.contains("innerColor")) {
			render.ring.innerColor =
				ReadVector4(ring.at("innerColor"), render.ring.innerColor);
		}

		render.ring.uvMode =
			ToRingUvMode(ring.value("uvMode", ToString(render.ring.uvMode)));
	}

	if (j.contains("cylinder")) {
		const json& cylinder = j.at("cylinder");
		render.cylinder.divisions = std::clamp(
			cylinder.value("divisions", render.cylinder.divisions),
			3u,
			256u
		);
		render.cylinder.topRadius =
			(std::max)(cylinder.value("topRadius", render.cylinder.topRadius), 0.0f);
		render.cylinder.bottomRadius =
			(std::max)(cylinder.value("bottomRadius", render.cylinder.bottomRadius), 0.0f);
		render.cylinder.height =
			(std::max)(cylinder.value("height", render.cylinder.height), 0.001f);
		render.cylinder.startAngle =
			cylinder.value("startAngle", render.cylinder.startAngle);
		render.cylinder.endAngle =
			cylinder.value("endAngle", render.cylinder.endAngle);

		if (cylinder.contains("topColor")) {
			render.cylinder.topColor =
				ReadVector4(cylinder.at("topColor"), render.cylinder.topColor);
		}
		if (cylinder.contains("bottomColor")) {
			render.cylinder.bottomColor =
				ReadVector4(cylinder.at("bottomColor"), render.cylinder.bottomColor);
		}

		render.cylinder.uvMode = ToRingUvMode(
			cylinder.value("uvMode", ToString(render.cylinder.uvMode))
		);
	}
}

void WriteBehavior(json& j, const ParticleManager::ParticleBehavior& b) {
	j["life"] = {
		{ "isLooping", b.life.isLooping },
		{ "loopDuration", b.life.loopDuration },
		{ "loopPingPong", b.life.loopPingPong },
		{ "lifeTimeMin", b.life.lifeTimeMin },
		{ "lifeTimeMax", b.life.lifeTimeMax },
		{ "enableLifeFade", b.life.enableLifeFade },
		{ "fadeOutStartRatio", b.life.fadeOutStartRatio }
	};

	j["scale"] = {
		{ "startScaleMin", ToJson(b.scale.startScaleMin) },
		{ "startScaleMax", ToJson(b.scale.startScaleMax) },
		{ "enableScaleOverLife", b.scale.enableScaleOverLife },
		{ "endScaleMin", ToJson(b.scale.endScaleMin) },
		{ "endScaleMax", ToJson(b.scale.endScaleMax) },
		{ "lockXZRatio", b.scale.lockXZRatio },
		{ "depthToWidthRatio", b.scale.depthToWidthRatio }
	};

	j["rotation"] = {
		{ "initialRotationMin", ToJson(b.rotation.initialRotationMin) },
		{ "initialRotationMax", ToJson(b.rotation.initialRotationMax) },
		{ "enableRotationOverTime", b.rotation.enableRotationOverTime },
		{ "rotationSpeed", ToJson(b.rotation.rotationSpeed) },
		{ "alignToVelocity", b.rotation.alignToVelocity },
		{ "alignAxis", ToString(b.rotation.alignAxis) }
	};

	j["motion"]["mode"] = ToString(b.motion.mode);

	j["motion"]["linear"] = {
		{ "baseVelocity", ToJson(b.motion.linear.baseVelocity) },
		{ "velocityRandomRange", ToJson(b.motion.linear.velocityRandomRange) },
		{ "enableAcceleration", b.motion.linear.enableAcceleration },
		{ "baseAcceleration", ToJson(b.motion.linear.baseAcceleration) },
		{ "accelerationRandomRange", ToJson(b.motion.linear.accelerationRandomRange) }
	};

	j["motion"]["sway"] = {
		{ "amplitude", b.motion.sway.amplitude },
		{ "frequency", b.motion.sway.frequency }
	};

	j["motion"]["vortex"] = {
		{ "useEmitterOffset", b.motion.vortex.useEmitterOffset },
		{ "center", ToJson(b.motion.vortex.center) },
		{ "axis", ToString(b.motion.vortex.axis) },
		{ "angularSpeedMin", b.motion.vortex.angularSpeedMin },
		{ "angularSpeedMax", b.motion.vortex.angularSpeedMax },
		{ "inwardSpeedMin", b.motion.vortex.inwardSpeedMin },
		{ "inwardSpeedMax", b.motion.vortex.inwardSpeedMax },
		{ "verticalSpeedMin", b.motion.vortex.verticalSpeedMin },
		{ "verticalSpeedMax", b.motion.vortex.verticalSpeedMax }
	};

	j["motion"]["pointField"] = {
		{ "enabled", b.motion.pointField.enabled },
		{ "useEmitterOffset", b.motion.pointField.useEmitterOffset },
		{ "center", ToJson(b.motion.pointField.center) },
		{ "radius", b.motion.pointField.radius },
		{ "attractionStrength", b.motion.pointField.attractionStrength },
		{ "repulsionStrength", b.motion.pointField.repulsionStrength },
		{ "orbitStrength", b.motion.pointField.orbitStrength },
		{ "orbitAxis", ToJson(b.motion.pointField.orbitAxis) },
		{ "falloff", b.motion.pointField.falloff },
		{ "damping", b.motion.pointField.damping }
	};

	j["motion"]["wind"] = {
		{ "enabled", b.motion.wind.enabled },
		{ "useEmitterOffset", b.motion.wind.useEmitterOffset },
		{ "center", ToJson(b.motion.wind.center) },
		{ "size", ToJson(b.motion.wind.size) },
		{ "direction", ToJson(b.motion.wind.direction) },
		{ "strength", b.motion.wind.strength },
		{ "smoothVelocity", b.motion.wind.smoothVelocity },
		{ "acceleration", b.motion.wind.acceleration },
		{ "recoverOutsideField", b.motion.wind.recoverOutsideField },
		{ "deceleration", b.motion.wind.deceleration },
		{ "enableBoundaryFalloff", b.motion.wind.enableBoundaryFalloff },
		{ "boundaryFalloff", b.motion.wind.boundaryFalloff },
		{ "turbulenceStrength", b.motion.wind.turbulenceStrength },
		{ "turbulenceFrequency", b.motion.wind.turbulenceFrequency },
		{ "turbulenceScale", b.motion.wind.turbulenceScale }
	};

	j["color"] = {
		{ "mode", ToString(b.color.mode) },
		{ "startColorMin", ToJson(b.color.startColorMin) },
		{ "startColorMax", ToJson(b.color.startColorMax) },
		{ "endColorMin", ToJson(b.color.endColorMin) },
		{ "endColorMax", ToJson(b.color.endColorMax) },
		{ "randomColorMin", ToJson(b.color.randomColorMin) },
		{ "randomColorMax", ToJson(b.color.randomColorMax) },
		{ "randomColorChangeIntervalMin", b.color.randomColorChangeIntervalMin },
		{ "randomColorChangeIntervalMax", b.color.randomColorChangeIntervalMax },
		{ "randomColorLerpSpeed", b.color.randomColorLerpSpeed }
	};
	if (b.color.interpolateRange) j["color"]["sampling"] = "BetweenColors";

	WriteRender(j["render"], b.render);
}

void ReadBehavior(const json& j, ParticleManager::ParticleBehavior& b) {
	if (j.contains("life")) {
		const json& life = j.at("life");
		b.life.isLooping = life.value("isLooping", b.life.isLooping);
		b.life.loopDuration =
			(std::max)(life.value("loopDuration", b.life.loopDuration), 0.001f);
		b.life.loopPingPong =
			life.value("loopPingPong", b.life.loopPingPong);
		b.life.lifeTimeMin = life.value("lifeTimeMin", b.life.lifeTimeMin);
		b.life.lifeTimeMax = life.value("lifeTimeMax", b.life.lifeTimeMax);
		b.life.enableLifeFade = life.value("enableLifeFade", b.life.enableLifeFade);
		b.life.fadeOutStartRatio = life.value("fadeOutStartRatio", b.life.fadeOutStartRatio);
	}

	if (j.contains("scale")) {
		const json& scale = j.at("scale");
		if (scale.contains("startScaleMin")) b.scale.startScaleMin = ReadVector3(scale.at("startScaleMin"), b.scale.startScaleMin);
		if (scale.contains("startScaleMax")) b.scale.startScaleMax = ReadVector3(scale.at("startScaleMax"), b.scale.startScaleMax);
		b.scale.enableScaleOverLife = scale.value("enableScaleOverLife", b.scale.enableScaleOverLife);
		// 旧XY試作の値は、対応する新キーが省略されたときだけXZ設定として読む。
		b.scale.lockXZRatio = scale.value(scale.contains("lockXZRatio") ? "lockXZRatio" : "lockXYRatio", false);
		const float ratio = scale.value(scale.contains("depthToWidthRatio") ? "depthToWidthRatio" : "heightToWidthRatio", 1.0f);
		b.scale.depthToWidthRatio = std::isfinite(ratio) && ratio >= 0.0f ? ratio : 1.0f;
		if (scale.contains("endScaleMin")) b.scale.endScaleMin = ReadVector3(scale.at("endScaleMin"), b.scale.endScaleMin);
		if (scale.contains("endScaleMax")) b.scale.endScaleMax = ReadVector3(scale.at("endScaleMax"), b.scale.endScaleMax);
	}

	if (j.contains("rotation")) {
		const json& rotation = j.at("rotation");
		if (rotation.contains("initialRotationMin")) {
			b.rotation.initialRotationMin =
				ReadVector3(rotation.at("initialRotationMin"), b.rotation.initialRotationMin);
		}
		if (rotation.contains("initialRotationMax")) {
			b.rotation.initialRotationMax =
				ReadVector3(rotation.at("initialRotationMax"), b.rotation.initialRotationMax);
		}
		b.rotation.enableRotationOverTime = rotation.value(
			"enableRotationOverTime",
			b.rotation.enableRotationOverTime
		);
		if (rotation.contains("rotationSpeed")) {
			b.rotation.rotationSpeed =
				ReadVector3(rotation.at("rotationSpeed"), b.rotation.rotationSpeed);
		}
		b.rotation.alignToVelocity = rotation.value(
			"alignToVelocity",
			b.rotation.alignToVelocity
		);
		b.rotation.alignAxis = ToParticleAlignmentAxis(
			rotation.value("alignAxis", ToString(b.rotation.alignAxis))
		);
	}

	if (j.contains("motion")) {
		const json& motion = j.at("motion");

		b.motion.mode = ToMovementMode(motion.value("mode", ToString(b.motion.mode)));

		if (motion.contains("linear")) {
			const json& linear = motion.at("linear");
			if (linear.contains("baseVelocity")) b.motion.linear.baseVelocity = ReadVector3(linear.at("baseVelocity"), b.motion.linear.baseVelocity);
			if (linear.contains("velocityRandomRange")) b.motion.linear.velocityRandomRange = ReadVector3(linear.at("velocityRandomRange"), b.motion.linear.velocityRandomRange);
			b.motion.linear.enableAcceleration = linear.value("enableAcceleration", b.motion.linear.enableAcceleration);
			if (linear.contains("baseAcceleration")) b.motion.linear.baseAcceleration = ReadVector3(linear.at("baseAcceleration"), b.motion.linear.baseAcceleration);
			if (linear.contains("accelerationRandomRange")) b.motion.linear.accelerationRandomRange = ReadVector3(linear.at("accelerationRandomRange"), b.motion.linear.accelerationRandomRange);
		}

		if (motion.contains("sway")) {
			const json& sway = motion.at("sway");
			b.motion.sway.amplitude = sway.value("amplitude", b.motion.sway.amplitude);
			b.motion.sway.frequency = sway.value("frequency", b.motion.sway.frequency);
		}

		if (motion.contains("vortex")) {
			const json& vortex = motion.at("vortex");
			b.motion.vortex.useEmitterOffset = vortex.value("useEmitterOffset", b.motion.vortex.useEmitterOffset);
			if (vortex.contains("center")) b.motion.vortex.center = ReadVector3(vortex.at("center"), b.motion.vortex.center);
			b.motion.vortex.axis = ToVortexAxis(vortex.value("axis", ToString(b.motion.vortex.axis)));
			b.motion.vortex.angularSpeedMin = vortex.value("angularSpeedMin", b.motion.vortex.angularSpeedMin);
			b.motion.vortex.angularSpeedMax = vortex.value("angularSpeedMax", b.motion.vortex.angularSpeedMax);
			b.motion.vortex.inwardSpeedMin = vortex.value("inwardSpeedMin", b.motion.vortex.inwardSpeedMin);
			b.motion.vortex.inwardSpeedMax = vortex.value("inwardSpeedMax", b.motion.vortex.inwardSpeedMax);
			b.motion.vortex.verticalSpeedMin = vortex.value("verticalSpeedMin", b.motion.vortex.verticalSpeedMin);
			b.motion.vortex.verticalSpeedMax = vortex.value("verticalSpeedMax", b.motion.vortex.verticalSpeedMax);
			CollapseMaxToMin(b.motion.vortex.angularSpeedMin, b.motion.vortex.angularSpeedMax);
			CollapseMaxToMin(b.motion.vortex.inwardSpeedMin, b.motion.vortex.inwardSpeedMax);
			CollapseMaxToMin(b.motion.vortex.verticalSpeedMin, b.motion.vortex.verticalSpeedMax);
		}

		if (motion.contains("pointField")) {
			const json& field = motion.at("pointField");
			b.motion.pointField.enabled = field.value("enabled", b.motion.pointField.enabled);
			b.motion.pointField.useEmitterOffset = field.value("useEmitterOffset", b.motion.pointField.useEmitterOffset);
			if (field.contains("center")) b.motion.pointField.center = ReadVector3(field.at("center"), b.motion.pointField.center);
			b.motion.pointField.radius = field.value("radius", b.motion.pointField.radius);
			b.motion.pointField.attractionStrength = field.value("attractionStrength", b.motion.pointField.attractionStrength);
			b.motion.pointField.repulsionStrength = field.value("repulsionStrength", b.motion.pointField.repulsionStrength);
			b.motion.pointField.orbitStrength = field.value("orbitStrength", b.motion.pointField.orbitStrength);
			if (field.contains("orbitAxis")) b.motion.pointField.orbitAxis = ReadVector3(field.at("orbitAxis"), b.motion.pointField.orbitAxis);
			b.motion.pointField.falloff = field.value("falloff", b.motion.pointField.falloff);
			b.motion.pointField.damping = field.value("damping", b.motion.pointField.damping);
		}

		if (motion.contains("wind")) {
			const json& wind = motion.at("wind");
			b.motion.wind.enabled = wind.value("enabled", b.motion.wind.enabled);
			b.motion.wind.useEmitterOffset =
				wind.value("useEmitterOffset", b.motion.wind.useEmitterOffset);
			if (wind.contains("center")) {
				b.motion.wind.center = ReadVector3(wind.at("center"), b.motion.wind.center);
			}
			if (wind.contains("size")) {
				b.motion.wind.size = ReadVector3(wind.at("size"), b.motion.wind.size);
			}
			if (wind.contains("direction")) {
				b.motion.wind.direction =
					ReadVector3(wind.at("direction"), b.motion.wind.direction);
			}
			b.motion.wind.strength = wind.value("strength", b.motion.wind.strength);
			b.motion.wind.smoothVelocity = wind.value("smoothVelocity", b.motion.wind.smoothVelocity);
			b.motion.wind.acceleration = wind.value("acceleration", b.motion.wind.acceleration);
			b.motion.wind.recoverOutsideField = wind.value("recoverOutsideField", b.motion.wind.recoverOutsideField);
			b.motion.wind.deceleration = wind.value("deceleration", b.motion.wind.deceleration);
			b.motion.wind.enableBoundaryFalloff = wind.value("enableBoundaryFalloff", b.motion.wind.enableBoundaryFalloff);
			b.motion.wind.boundaryFalloff = wind.value("boundaryFalloff", b.motion.wind.boundaryFalloff);
			b.motion.wind.turbulenceStrength =
				wind.value("turbulenceStrength", b.motion.wind.turbulenceStrength);
			b.motion.wind.turbulenceFrequency =
				wind.value("turbulenceFrequency", b.motion.wind.turbulenceFrequency);
			b.motion.wind.turbulenceScale =
				wind.value("turbulenceScale", b.motion.wind.turbulenceScale);
		}
	}

	if (j.contains("color")) {
		const json& color = j.at("color");

		b.color.mode = ToColorChangeMode(color.value("mode", ToString(b.color.mode)));
		b.color.interpolateRange = color.value("sampling", std::string{}) == "BetweenColors";
		if (color.contains("startColorMin")) b.color.startColorMin = ReadVector4(color.at("startColorMin"), b.color.startColorMin);
		if (color.contains("startColorMax")) b.color.startColorMax = ReadVector4(color.at("startColorMax"), b.color.startColorMax);
		if (color.contains("endColorMin")) b.color.endColorMin = ReadVector4(color.at("endColorMin"), b.color.endColorMin);
		if (color.contains("endColorMax")) b.color.endColorMax = ReadVector4(color.at("endColorMax"), b.color.endColorMax);
		if (color.contains("randomColorMin")) b.color.randomColorMin = ReadVector4(color.at("randomColorMin"), b.color.randomColorMin);
		if (color.contains("randomColorMax")) b.color.randomColorMax = ReadVector4(color.at("randomColorMax"), b.color.randomColorMax);

		b.color.randomColorChangeIntervalMin = color.value("randomColorChangeIntervalMin", b.color.randomColorChangeIntervalMin);
		b.color.randomColorChangeIntervalMax = color.value("randomColorChangeIntervalMax", b.color.randomColorChangeIntervalMax);
		b.color.randomColorLerpSpeed = color.value("randomColorLerpSpeed", b.color.randomColorLerpSpeed);
	}

	if (j.contains("render")) {
		ReadRender(j.at("render"), b.render);
	}
}

} // namespace

namespace ParticleEffectResource {

static bool SerializeEffect(const ParticleEffectDesc& effect, std::string& text) {
	json root;

	root["name"] = effect.name;
	root["textureFilePath"] = effect.textureFilePath;
	root["simulationType"] = ToString(effect.simulationType);
	root["blendMode"] = ToString(effect.blendMode);

	root["emitter"] = {
		{ "translate", ToJson(effect.emitter.translate) },
		{ "spawnSize", ToJson(effect.emitter.spawnSize) },
		{ "count", effect.emitter.count },
		{ "frequency", effect.emitter.frequency },
		{ "isActive", effect.emitter.isActive }
	};
	const auto& region = effect.emitter.spawnRegion;
	if (region.shape != ParticleSpawnShape::Box) {
		if (!std::isfinite(region.radius) || region.radius < 0.0f) return false;
		root["emitter"]["spawnShape"] = region.shape == ParticleSpawnShape::DiskXZ ? "DiskXZ" : "Sphere";
		root["emitter"]["spawnRadius"] = region.radius;
	}

	root["lightning"] = {
		{ "enabled", effect.lightning.enabled },
		{ "startOffset", ToJson(effect.lightning.startOffset) },
		{ "endOffset", ToJson(effect.lightning.endOffset) },
		{ "randomRange", ToJson(effect.lightning.randomRange) },
		{ "coreColor", ToJson(effect.lightning.coreColor) },
		{ "branchColor", ToJson(effect.lightning.branchColor) },
		{ "jitter", effect.lightning.jitter },
		{ "branchLength", effect.lightning.branchLength },
		{ "branchProbability", effect.lightning.branchProbability },
		{ "thickness", effect.lightning.thickness },
		{ "duration", effect.lightning.duration },
		{ "segmentCount", effect.lightning.segmentCount },
		{ "flashExposure", effect.lightning.flashExposure },
		{ "flashExposureValue", effect.lightning.flashExposureValue },
		{ "flashReturnSpeed", effect.lightning.flashReturnSpeed }
	};

	WriteBehavior(root["behavior"], effect.behavior);

	std::ostringstream output;
	output << std::setw(2) << root << '\n';
	text = output.str();
	return true;
}

bool Save(const std::string& filePath, const ParticleEffectDesc& effect) {
	std::string text;
	return SerializeEffect(effect, text) && EditableResourcePath::WriteTextAtomically(StringUtility::ToPath(filePath), text);
}

static bool IsLegacyEffectEnvelope(const json& root) {
	return root.is_object() && !root.contains("effectKind") &&
		!root.contains("weaponTrail") && !root.contains("raymarchVolume");
}

static bool ReadEffect(const json& root, ParticleEffectDesc& outEffect) {
	if (!IsLegacyEffectEnvelope(root)) return false;
	// Load into a fresh descriptor so missing optional fields do not inherit
	// values from the previously selected effect.
	ParticleEffectDesc loaded{};
	try {
	loaded.name = root.value("name", loaded.name);
	loaded.textureFilePath = root.value("textureFilePath", loaded.textureFilePath);
	loaded.simulationType = ToSimulationType(
		root.value("simulationType", "CPU")
	);
	loaded.blendMode = ToBlendMode(root.value("blendMode", ToString(loaded.blendMode)));

	if (root.contains("emitter")) {
		const json& emitter = root.at("emitter");

		if (emitter.contains("translate")) {
			loaded.emitter.translate = ReadVector3(emitter.at("translate"), loaded.emitter.translate);
		}
		if (emitter.contains("spawnSize")) {
			loaded.emitter.spawnSize = ReadVector3(emitter.at("spawnSize"), loaded.emitter.spawnSize);
		}
		// 旧素材と新しい形状指定が揃わない素材は既定の箱で扱う。
		const auto shape = emitter.value("spawnShape", std::string{"Box"});
		if (shape != "Box") {
			if (shape != "DiskXZ" && shape != "Sphere") return false;
			if (emitter.contains("spawnRadius")) {
				const auto& radiusValue = emitter.at("spawnRadius");
				if (!radiusValue.is_number()) return false;
				const float radius = radiusValue.get<float>();
				if (!std::isfinite(radius) || radius < 0.0f) return false;
				loaded.emitter.spawnRegion = {shape == "DiskXZ" ? ParticleSpawnShape::DiskXZ : ParticleSpawnShape::Sphere, radius};
			}
		}

		loaded.emitter.count = emitter.value("count", loaded.emitter.count);
		loaded.emitter.frequency =
			NormalizeEmitterFrequency(emitter.value("frequency", loaded.emitter.frequency));
		loaded.emitter.isActive = emitter.value("isActive", loaded.emitter.isActive);
	}

	if (root.contains("lightning")) {
		const json& lightning = root.at("lightning");

		loaded.lightning.enabled =
			lightning.value("enabled", loaded.lightning.enabled);
		if (lightning.contains("startOffset")) {
			loaded.lightning.startOffset =
				ReadVector3(lightning.at("startOffset"), loaded.lightning.startOffset);
		}
		if (lightning.contains("endOffset")) {
			loaded.lightning.endOffset =
				ReadVector3(lightning.at("endOffset"), loaded.lightning.endOffset);
		}
		if (lightning.contains("randomRange")) {
			loaded.lightning.randomRange =
				ReadVector3(lightning.at("randomRange"), loaded.lightning.randomRange);
		}
		if (lightning.contains("coreColor")) {
			loaded.lightning.coreColor =
				ReadVector4(lightning.at("coreColor"), loaded.lightning.coreColor);
		}
		if (lightning.contains("branchColor")) {
			loaded.lightning.branchColor =
				ReadVector4(lightning.at("branchColor"), loaded.lightning.branchColor);
		}

		loaded.lightning.jitter =
			lightning.value("jitter", loaded.lightning.jitter);
		loaded.lightning.branchLength =
			lightning.value("branchLength", loaded.lightning.branchLength);
		loaded.lightning.branchProbability =
			lightning.value("branchProbability", loaded.lightning.branchProbability);
		loaded.lightning.thickness =
			lightning.value("thickness", loaded.lightning.thickness);
		loaded.lightning.duration =
			lightning.value("duration", loaded.lightning.duration);
		loaded.lightning.segmentCount =
			lightning.value("segmentCount", loaded.lightning.segmentCount);
		loaded.lightning.flashExposure =
			lightning.value("flashExposure", loaded.lightning.flashExposure);
		loaded.lightning.flashExposureValue =
			lightning.value("flashExposureValue", loaded.lightning.flashExposureValue);
		loaded.lightning.flashReturnSpeed =
			lightning.value("flashReturnSpeed", loaded.lightning.flashReturnSpeed);
	}

	if (root.contains("behavior")) {
		ReadBehavior(root.at("behavior"), loaded.behavior);
	}
	} catch (...) {
		return false;
	}

	outEffect = loaded;
	return true;
}

bool Load(const std::string& filePath, ParticleEffectDesc& outEffect) {
	const std::filesystem::path resolvedPath = EditableResourcePath::Resolve(StringUtility::ToPath(filePath));
	const std::filesystem::path candidates[] = {
		resolvedPath,
		EditableResourcePath::BackupPath(resolvedPath)
	};
	for (const auto& candidate : candidates) {
		std::string text;
		if (!EditableResourcePath::ReadTextFile(candidate, text)) continue;
		json root;
		try {
			root = json::parse(text);
		} catch (...) {
			continue;
		}
		return ReadEffect(root, outEffect);
	}
	return false;
}

static bool HasParticleTextureMetadata(const std::string& texturePath) {
	const auto resolved = EditableResourcePath::ResolveResource(StringUtility::ToPath(texturePath));
	const auto* format = TextureFormat::FindByPath(resolved);
	if (!format) return false;
	std::error_code error;
	if (!std::filesystem::is_regular_file(resolved, error)) return false;

	// TextureManagerと同じ形式で照会し、候補収集では画素を展開しない。
	DirectX::TexMetadata metadata{};
	HRESULT result = E_FAIL;
	switch (format->decoder) {
	case TextureFormat::Decoder::Dds:
		result = DirectX::GetMetadataFromDDSFile(resolved.c_str(), DirectX::DDS_FLAGS_NONE, metadata);
		break;
	case TextureFormat::Decoder::Tga:
		result = DirectX::GetMetadataFromTGAFile(resolved.c_str(), DirectX::TGA_FLAGS_NONE, metadata);
		break;
	case TextureFormat::Decoder::Hdr:
		result = DirectX::GetMetadataFromHDRFile(resolved.c_str(), metadata);
		break;
	case TextureFormat::Decoder::Wic:
		result = DirectX::GetMetadataFromWICFile(resolved.c_str(), DirectX::WIC_FLAGS_NONE, metadata);
		break;
	}
	return SUCCEEDED(result) && metadata.dimension == DirectX::TEX_DIMENSION_TEXTURE2D &&
		metadata.arraySize == 1 && metadata.width > 0 && metadata.height > 0;
}

static bool IsWithin(const std::filesystem::path& path, const std::filesystem::path& directory) {
	const auto relative = path.lexically_relative(directory);
	return !relative.empty() && relative != "." && *relative.begin() != "..";
}

static std::filesystem::path ReadTypedAsset(const std::string& filePath, json& root) {
	if (filePath.find('\0') != std::string::npos) return {};
	const auto logical = StringUtility::ToPath(filePath).lexically_normal();
	const std::filesystem::path directory = "resources/particles";
	if (logical.has_root_path() || !IsWithin(logical, directory) || logical.extension() != ".json") return {};
	const auto resources = std::filesystem::canonical(EditableResourcePath::Resolve("resources"));
	const auto resolved = std::filesystem::canonical(EditableResourcePath::Resolve(logical));
	if (!IsWithin(resolved, resources / "particles") || resolved.extension() != ".json") return {};
	std::string text;
	if (!std::filesystem::is_regular_file(resolved) || !EditableResourcePath::ReadTextFile(resolved, text)) return {};
	root = json::parse(text);
	return resolved;
}

static bool FiniteVector(const Vector3& v) {
	return std::isfinite(v.x) && std::isfinite(v.y) && std::isfinite(v.z);
}

static bool ValidLinearColor(const Vector3& v) {
	return FiniteVector(v) && v.x >= 0.0f && v.y >= 0.0f && v.z >= 0.0f;
}

static bool ValidWeaponTrailVolumeOverlay(const WeaponTrailVolumeOverlayDesc& overlay) {
	return std::isfinite(overlay.halfThickness) && overlay.halfThickness > 0.0f &&
		std::isfinite(overlay.edgeSoftness) && overlay.edgeSoftness >= 0.0f &&
		overlay.edgeSoftness <= overlay.halfThickness &&
		std::isfinite(overlay.emissionIntensity) && overlay.emissionIntensity > 0.0f;
}

bool ValidateWeaponTrailEffect(const WeaponTrailEffectDesc& effect) {
	try {
		if (effect.textureFilePath.find('\0') != std::string::npos) return false;
		const auto path = StringUtility::ToPath(effect.textureFilePath).lexically_normal();
		return !path.has_root_path() && IsWithin(path, "resources") && ValidLinearColor(effect.color) &&
			std::isfinite(effect.opacity) && effect.opacity >= 0.0f && effect.opacity <= 1.0f &&
			std::isfinite(effect.lifetimeSeconds) && effect.lifetimeSeconds > 0.0f && effect.lifetimeSeconds <= 0.5f &&
			(effect.blendMode == WeaponTrailBlendMode::Alpha || effect.blendMode == WeaponTrailBlendMode::Add) &&
			(!effect.volumeOverlay || ValidWeaponTrailVolumeOverlay(*effect.volumeOverlay));
	} catch (const std::exception&) {
		return false;
	}
}

bool ValidateRaymarchVolumeEffect(const RaymarchVolumeEffectDesc& effect) {
	return (effect.shape == RaymarchVolumeShape::Sphere || effect.shape == RaymarchVolumeShape::Capsule) &&
		std::isfinite(effect.radius) && effect.radius > 0.0f && std::isfinite(effect.capsuleHalfLength) &&
		effect.capsuleHalfLength >= 0.0f && effect.radius + effect.capsuleHalfLength <= 1000.0f &&
		ValidLinearColor(effect.color) && std::isfinite(effect.emissionIntensity) && effect.emissionIntensity >= 0.0f &&
		std::isfinite(effect.density) && effect.density >= 0.0f &&
		std::isfinite(effect.edgeThickness) && effect.edgeThickness > 0.0f && effect.edgeThickness <= effect.radius &&
		std::isfinite(effect.noiseAmount) && effect.noiseAmount >= 0.0f && effect.noiseAmount <= 1.0f &&
		std::isfinite(effect.noiseFrequency) && effect.noiseFrequency > 0.0f && FiniteVector(effect.flowVelocity) &&
		std::isfinite(effect.lifetimeSeconds) && effect.lifetimeSeconds > 0.0f;
}

static bool HasTrailTexture(const WeaponTrailEffectDesc& effect) {
	const auto resources = std::filesystem::canonical(EditableResourcePath::ResolveResource("resources"));
	const auto resolved = std::filesystem::canonical(EditableResourcePath::ResolveResource(
		StringUtility::ToPath(effect.textureFilePath)));
	return IsWithin(resolved, resources) && HasParticleTextureMetadata(effect.textureFilePath);
}

static float ReadTypedNumber(const json& value) {
	if (!value.is_number()) throw std::invalid_argument("Effect asset number");
	return value.get<float>();
}

static Vector3 ReadTypedVector(const json& value) {
	if (!value.is_array() || value.size() != 3) throw std::invalid_argument("Effect asset XYZ");
	return {ReadTypedNumber(value.at(0)), ReadTypedNumber(value.at(1)), ReadTypedNumber(value.at(2))};
}

static bool MatchesTypedEnvelope(const json& root, const char* kind, const char* body) {
	if (!root.is_object() || root.size() != 3 || !root.contains("version") || !root.contains(body)) return false;
	const auto& version = root.at("version");
	return root.value("effectKind", std::string{}) == kind && version.is_number_integer() && version == 1 &&
		root.at(body).is_object();
}

static std::optional<WeaponTrailVolumeOverlayDesc> DecodeWeaponTrailVolumeOverlay(const json& value) {
	if (!value.is_object() || value.size() != 3) return std::nullopt;
	const auto thickness = value.find("halfThickness");
	const auto softness = value.find("edgeSoftness");
	const auto intensity = value.find("emissionIntensity");
	if (thickness == value.end() || softness == value.end() || intensity == value.end() ||
		!thickness->is_number() || !softness->is_number() || !intensity->is_number()) return std::nullopt;
	const double halfThickness = thickness->get<double>();
	const double edgeSoftness = softness->get<double>();
	const double emissionIntensity = intensity->get<double>();
	constexpr double maxFloat = (std::numeric_limits<float>::max)();
	if (!std::isfinite(halfThickness) || halfThickness <= 0.0 || halfThickness > maxFloat ||
		!std::isfinite(edgeSoftness) || edgeSoftness < 0.0 || edgeSoftness > halfThickness ||
		!std::isfinite(emissionIntensity) || emissionIntensity <= 0.0 || emissionIntensity > maxFloat) {
		return std::nullopt;
	}
	// float化で正の値が0に丸まる場合も、保存値と同じ制約で判定する。
	const WeaponTrailVolumeOverlayDesc overlay{
		static_cast<float>(halfThickness), static_cast<float>(edgeSoftness),
		static_cast<float>(emissionIntensity)
	};
	if (!ValidWeaponTrailVolumeOverlay(overlay)) return std::nullopt;
	return overlay;
}

static bool DecodeWeaponTrail(const json& root, WeaponTrailEffectDesc& out) {
	if (!MatchesTypedEnvelope(root, "WeaponTrail", "weaponTrail")) return false;
	const auto& body = root.at("weaponTrail");
	const auto overlay = body.find("volumeOverlay");
	if (body.size() != (overlay == body.end() ? 5u : 6u)) return false;
	WeaponTrailEffectDesc effect;
	effect.textureFilePath = body.at("textureFilePath").get<std::string>();
	effect.color = ReadTypedVector(body.at("color"));
	effect.opacity = ReadTypedNumber(body.at("opacity"));
	effect.lifetimeSeconds = ReadTypedNumber(body.at("lifetimeSeconds"));
	const auto blend = body.at("blendMode").get<std::string>();
	if (blend == "Alpha") effect.blendMode = WeaponTrailBlendMode::Alpha;
	else if (blend == "Add") effect.blendMode = WeaponTrailBlendMode::Add;
	else return false;
	// 追加項目の破損時も、既存の帯は分類・読込できるようにする。
	if (overlay != body.end()) {
		effect.volumeOverlay = DecodeWeaponTrailVolumeOverlay(*overlay);
		effect.volumeOverlayInvalid = !effect.volumeOverlay.has_value();
	}
	if (!ValidateWeaponTrailEffect(effect)) return false;
	out = std::move(effect);
	return true;
}

static bool DecodeRaymarchVolume(const json& root, RaymarchVolumeEffectDesc& out) {
	if (!MatchesTypedEnvelope(root, "RaymarchVolume", "raymarchVolume")) return false;
	const auto& body = root.at("raymarchVolume");
	if (body.size() != 11) return false;
	RaymarchVolumeEffectDesc effect;
	const auto shape = body.at("shape").get<std::string>();
	if (shape == "Sphere") effect.shape = RaymarchVolumeShape::Sphere;
	else if (shape == "Capsule") effect.shape = RaymarchVolumeShape::Capsule;
	else return false;
	effect.radius = ReadTypedNumber(body.at("radius"));
	effect.capsuleHalfLength = ReadTypedNumber(body.at("capsuleHalfLength"));
	effect.color = ReadTypedVector(body.at("color"));
	effect.emissionIntensity = ReadTypedNumber(body.at("emissionIntensity"));
	effect.density = ReadTypedNumber(body.at("density"));
	effect.edgeThickness = ReadTypedNumber(body.at("edgeThickness"));
	effect.noiseAmount = ReadTypedNumber(body.at("noiseAmount"));
	effect.noiseFrequency = ReadTypedNumber(body.at("noiseFrequency"));
	effect.flowVelocity = ReadTypedVector(body.at("flowVelocity"));
	effect.lifetimeSeconds = ReadTypedNumber(body.at("lifetimeSeconds"));
	if (!ValidateRaymarchVolumeEffect(effect)) return false;
	out = effect;
	return true;
}

static json EncodeWeaponTrail(const WeaponTrailEffectDesc& effect) {
	json body = {
		{"textureFilePath", effect.textureFilePath}, {"color", ToJson(effect.color)}, {"opacity", effect.opacity},
		{"blendMode", effect.blendMode == WeaponTrailBlendMode::Add ? "Add" : "Alpha"},
		{"lifetimeSeconds", effect.lifetimeSeconds}
	};
	if (effect.volumeOverlay) {
		const auto& overlay = *effect.volumeOverlay;
		body["volumeOverlay"] = {
			{"halfThickness", overlay.halfThickness}, {"edgeSoftness", overlay.edgeSoftness},
			{"emissionIntensity", overlay.emissionIntensity}
		};
	}
	return {{"effectKind", "WeaponTrail"}, {"version", 1}, {"weaponTrail", std::move(body)}};
}

static json EncodeRaymarchVolume(const RaymarchVolumeEffectDesc& effect) {
	return {{"effectKind", "RaymarchVolume"}, {"version", 1}, {"raymarchVolume", {
		{"shape", effect.shape == RaymarchVolumeShape::Capsule ? "Capsule" : "Sphere"}, {"radius", effect.radius},
		{"capsuleHalfLength", effect.capsuleHalfLength}, {"color", ToJson(effect.color)},
		{"emissionIntensity", effect.emissionIntensity}, {"density", effect.density}, {"edgeThickness", effect.edgeThickness},
		{"noiseAmount", effect.noiseAmount}, {"noiseFrequency", effect.noiseFrequency},
		{"flowVelocity", ToJson(effect.flowVelocity)}, {"lifetimeSeconds", effect.lifetimeSeconds}
	}}};
}

ParticleEffectKind ReadEffectKind(const std::string& filePath) {
	try {
		json root;
		if (ReadTypedAsset(filePath, root).empty()) return ParticleEffectKind::Invalid;
		if (IsLegacyEffectEnvelope(root)) {
			const auto simulation = root.value("simulationType", std::string{"CPU"});
			if (simulation == "CPU") return ParticleEffectKind::CpuParticle;
			if (simulation == "GPU") return ParticleEffectKind::GpuParticle;
			return ParticleEffectKind::Invalid;
		}
		WeaponTrailEffectDesc trail;
		if (DecodeWeaponTrail(root, trail)) return ParticleEffectKind::WeaponTrail;
		RaymarchVolumeEffectDesc volume;
		if (DecodeRaymarchVolume(root, volume)) return ParticleEffectKind::RaymarchVolume;
	} catch (const std::exception&) {
		return ParticleEffectKind::Invalid;
	}
	return ParticleEffectKind::Invalid;
}

bool LoadWeaponTrailEffect(const std::string& filePath, WeaponTrailEffectDesc& outEffect) {
	try {
		json root;
		WeaponTrailEffectDesc loaded;
		if (ReadTypedAsset(filePath, root).empty() || !DecodeWeaponTrail(root, loaded) || !HasTrailTexture(loaded)) return false;
		outEffect = std::move(loaded);
		return true;
	} catch (const std::exception&) {
		return false;
	}
}

bool LoadRaymarchVolumeEffect(const std::string& filePath, RaymarchVolumeEffectDesc& outEffect) {
	try {
		json root;
		return !ReadTypedAsset(filePath, root).empty() && DecodeRaymarchVolume(root, outEffect);
	} catch (const std::exception&) {
		return false;
	}
}

bool SaveWeaponTrailEffect(const std::string& filePath, const WeaponTrailEffectDesc& effect) {
	try {
		json root;
		const auto target = ReadTypedAsset(filePath, root);
		return !target.empty() && MatchesTypedEnvelope(root, "WeaponTrail", "weaponTrail") &&
			ValidateWeaponTrailEffect(effect) && HasTrailTexture(effect) &&
			EditableResourcePath::WriteTextAtomically(target, EncodeWeaponTrail(effect).dump(2));
	} catch (const std::exception&) {
		return false;
	}
}

bool SaveRaymarchVolumeEffect(const std::string& filePath, const RaymarchVolumeEffectDesc& effect) {
	try {
		json root;
		const auto target = ReadTypedAsset(filePath, root);
		return !target.empty() && MatchesTypedEnvelope(root, "RaymarchVolume", "raymarchVolume") &&
			ValidateRaymarchVolumeEffect(effect) &&
			EditableResourcePath::WriteTextAtomically(target, EncodeRaymarchVolume(effect).dump(2));
	} catch (const std::exception&) {
		return false;
	}
}

static CreateResult CreateEffectFile(const std::string& name, std::string& outFilePath, ParticleEffectKind kind) {
	try {
		if (name.empty() || name.find_first_of("<>:\"/\\|?*") != std::string::npos ||
			std::any_of(name.begin(), name.end(), [](unsigned char ch) { return ch < 32; })) return CreateResult::InvalidName;
		auto filename = StringUtility::ToPath(name);
		if (StringUtility::ToUtf8(filename) != name || filename.has_parent_path()) return CreateResult::InvalidName;
		if (_wcsicmp(filename.extension().c_str(), L".json") == 0) filename.replace_extension();
		const auto& stem = filename.native();
		if (stem.empty() || stem.front() == L'.' || stem.back() == L'.' || stem.back() == L' ' || stem.size() + 5 > 255)
			return CreateResult::InvalidName;
		const auto device = stem.substr(0, stem.find(L'.'));
		if (_wcsicmp(device.c_str(), L"CON") == 0 || _wcsicmp(device.c_str(), L"PRN") == 0 ||
			_wcsicmp(device.c_str(), L"AUX") == 0 || _wcsicmp(device.c_str(), L"NUL") == 0 ||
			(device.size() == 4 && (_wcsnicmp(device.c_str(), L"COM", 3) == 0 || _wcsnicmp(device.c_str(), L"LPT", 3) == 0) &&
				std::wstring_view(L"123456789¹²³").find(device[3]) != std::wstring_view::npos)) return CreateResult::InvalidName;

		ParticleEffectDesc effect;
		effect.name = StringUtility::ToUtf8(filename);
		filename += L".json";
		const auto project = EditableResourcePath::FindProjectRoot();
		if (project.empty()) return CreateResult::WriteFailed;
		const auto directory = std::filesystem::canonical(project / "resources") / "particles";
		std::filesystem::create_directories(directory);
		if (std::filesystem::canonical(directory) != directory) return CreateResult::WriteFailed;
		const auto target = directory / filename;
		if (std::filesystem::exists(target)) return CreateResult::AlreadyExists;
		std::string text;
		if (kind == ParticleEffectKind::WeaponTrail) {
			const WeaponTrailEffectDesc trail;
			if (!HasTrailTexture(trail)) return CreateResult::TextureUnavailable;
			text = EncodeWeaponTrail(trail).dump(2);
		} else if (kind == ParticleEffectKind::RaymarchVolume) {
			text = EncodeRaymarchVolume(RaymarchVolumeEffectDesc{}).dump(2);
		} else {
			if (!HasParticleTextureMetadata(effect.textureFilePath)) return CreateResult::TextureUnavailable;
			if (!SerializeEffect(effect, text)) return CreateResult::WriteFailed;
		}
		auto logicalPath = StringUtility::ToUtf8(std::filesystem::path("resources/particles") / filename);

		// 別Editorも同名素材を作成できるため、同じディレクトリで書き終えたファイルを置換なしで公開する。
		wchar_t temporary[MAX_PATH]{};
		if (!GetTempFileNameW(directory.c_str(), L"pfx", 0, temporary)) return CreateResult::WriteFailed;
		std::ofstream file(temporary, std::ios::binary | std::ios::trunc);
		file.write(text.data(), static_cast<std::streamsize>(text.size()));
		file.close();
		if (!file || !MoveFileExW(temporary, target.c_str(), MOVEFILE_WRITE_THROUGH)) {
			const DWORD error = file ? GetLastError() : ERROR_WRITE_FAULT;
			DeleteFileW(temporary);
			return error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS ? CreateResult::AlreadyExists : CreateResult::WriteFailed;
		}
		outFilePath = std::move(logicalPath);
		return CreateResult::Created;
	} catch (const std::exception&) {
		return CreateResult::WriteFailed;
	}
}

CreateResult CreateForComponent(const std::string& name, std::string& outFilePath) {
	return CreateEffectFile(name, outFilePath, ParticleEffectKind::CpuParticle);
}

CreateResult CreateWeaponTrailEffect(const std::string& name, std::string& outFilePath) {
	return CreateEffectFile(name, outFilePath, ParticleEffectKind::WeaponTrail);
}

CreateResult CreateRaymarchVolumeEffect(const std::string& name, std::string& outFilePath) {
	return CreateEffectFile(name, outFilePath, ParticleEffectKind::RaymarchVolume);
}

enum class ComponentEffectUse { OneShotCpu, Component, WeaponSelectionAura };

static bool LoadValidatedComponentEffect(const std::string& filePath, ParticleEffectDesc& outEffect, ComponentEffectUse use) {
	try {
		if (filePath.find('\0') != std::string::npos) return false;
		const std::filesystem::path particleDirectory = "resources/particles";
		const auto logicalPath = StringUtility::ToPath(filePath).lexically_normal();
		const auto relativePath = logicalPath.lexically_relative(particleDirectory);
		if (logicalPath.has_root_path() || relativePath.empty() || *relativePath.begin() == ".." ||
			logicalPath.extension() != ".json") return false;

		std::error_code error;
		const auto resources = std::filesystem::canonical(EditableResourcePath::Resolve("resources"), error);
		if (error) return false;
		const auto resolved = std::filesystem::canonical(EditableResourcePath::Resolve(logicalPath), error);
		const auto inside = resolved.lexically_relative(resources / "particles");
		if (error || inside.empty() || *inside.begin() == ".." || resolved.extension() != ".json" ||
			!std::filesystem::is_regular_file(resolved, error)) return false;

		std::string text;
		if (!EditableResourcePath::ReadTextFile(resolved, text)) return false;
		const json root = json::parse(text);
		// 旧CPUレシピではsimulationTypeを省略できる。汎用Loadの未知値fallbackはここでは使わない。
		if (!IsLegacyEffectEnvelope(root) || root.value("name", std::string{}).empty() ||
			!root.contains("textureFilePath") || !root.contains("emitter")) return false;
		const auto simulation = root.value("simulationType", std::string{"CPU"});
		const bool gpu = simulation == "GPU";
		if (simulation != "CPU" && !(use == ComponentEffectUse::Component && gpu)) return false;
		const auto& emitter = root.at("emitter");
		if (!emitter.is_object() || (gpu && !emitter.contains("count"))) return false;
		if (emitter.contains("count")) {
			const auto& count = emitter.at("count");
			if (!count.is_number_integer() || count.get<uint64_t>() > (std::numeric_limits<uint32_t>::max)()) return false;
		}

		ParticleEffectDesc effect;
		// isActiveは自動Emitterのスイッチ。手動一発で使うレシピは無効化しない。
		if (!ReadEffect(root, effect) ||
			(use != ComponentEffectUse::WeaponSelectionAura && effect.behavior.life.isLooping) || effect.lightning.enabled ||
			effect.emitter.count == 0 || effect.textureFilePath.empty() ||
			effect.textureFilePath.find('\0') != std::string::npos ||
			!HasParticleTextureMetadata(effect.textureFilePath)) return false;
		auto& life = effect.behavior.life;
		if (use == ComponentEffectUse::WeaponSelectionAura) {
			const auto& render = effect.behavior.render;
			if (!render.depthTest || render.depthWrite ||
				!std::isfinite(life.lifeTimeMin) || !std::isfinite(life.lifeTimeMax) ||
				life.lifeTimeMin <= 0.0f || life.lifeTimeMax < life.lifeTimeMin) return false;
			if (life.isLooping) {
				// 汎用読込が下限へ補正する前の周期を検査する。
				const float period = root.at("behavior").at("life").value("loopDuration", ParticleManager::ParticleLifeDesc{}.loopDuration);
				if (!std::isfinite(period) || period <= 0.0f) return false;
			}
		}
		if (gpu) {
			if (!std::isfinite(life.lifeTimeMin) || !std::isfinite(life.lifeTimeMax) ||
				!std::isfinite(effect.emitter.frequency)) return false;
			// GpuParticle::ApplyEffectDescと同じ実効値で、行の発生回数と退役期限を扱う。
			effect.emitter.count = (std::min)(effect.emitter.count, GpuParticle::kMaxParticles);
			life.lifeTimeMin = (std::max)(0.01f, life.lifeTimeMin);
			life.lifeTimeMax = (std::max)(life.lifeTimeMin, life.lifeTimeMax);
		}

		outEffect = std::move(effect);
		return true;
	} catch (const std::exception&) {
		return false;
	}
}

bool LoadOneShotCpuEffect(const std::string& filePath, ParticleEffectDesc& outEffect) {
	return LoadValidatedComponentEffect(filePath, outEffect, ComponentEffectUse::OneShotCpu);
}

bool LoadWeaponSelectionAuraEffect(const std::string& filePath, ParticleEffectDesc& outEffect) {
	return LoadValidatedComponentEffect(filePath, outEffect, ComponentEffectUse::WeaponSelectionAura);
}

bool LoadComponentParticleEffect(const std::string& filePath, ParticleEffectDesc& outEffect) {
	return LoadValidatedComponentEffect(filePath, outEffect, ComponentEffectUse::Component);
}

bool PrepareParticleGroup(const ParticleEffectDesc& effect, bool clearParticles) {
	if (effect.simulationType == ParticleSimulationType::kGPU) {
		(void)clearParticles;
		return ParticleManager::GetInstance()->ApplyGpuParticleEffect(effect);
	}

	ParticleManager* particleManager = ParticleManager::GetInstance();

	if (!particleManager->CreateParticleGroupIfNeeded(
		effect.name,
		effect.textureFilePath
	)) {
		return false;
	}
	if (!particleManager->SetParticleGroupTexture(
		effect.name,
		effect.textureFilePath
	)) {
		return false;
	}

	particleManager->SetGroupBlendMode(effect.name, effect.blendMode);
	particleManager->SetGroupRenderDesc(effect.name, effect.behavior.render);

	if (clearParticles) {
		particleManager->ClearParticleGroup(effect.name);
	}
	return true;
}

void ApplyToEmitter(ParticleEmitter& emitter, const ParticleEffectDesc& effect) {
	if (effect.simulationType == ParticleSimulationType::kGPU) {
		ParticleManager::GetInstance()->ApplyGpuParticleEffect(effect);
		return;
	}

	emitter.SetTranslate(effect.emitter.translate);
	emitter.SetSpawnSize(effect.emitter.spawnSize);
	emitter.SetSpawnRegion(effect.emitter.spawnRegion);
	emitter.SetCount(effect.emitter.count);
	emitter.SetFrequency(effect.emitter.frequency);
	emitter.SetActive(effect.emitter.isActive);
	emitter.SetBehavior(effect.behavior);
	emitter.SetLightning(effect.lightning);
}

ParticleEmitter* CreateEmitter(const ParticleEffectDesc& effect) {
	if (effect.simulationType == ParticleSimulationType::kGPU) {
		ParticleManager::GetInstance()->ApplyGpuParticleEffect(effect);
		return nullptr;
	}

	if (!PrepareParticleGroup(effect, true)) {
		return nullptr;
	}

	ParticleEmitter* emitter = new ParticleEmitter();
	emitter->Initialize(ParticleManager::GetInstance(), effect.name);
	ApplyToEmitter(*emitter, effect);

	return emitter;
}

} // namespace ParticleEffectResource
