// 役割: GameFlowの保存値を読取り、既存Systemへ渡す値型Requestだけを生成する。
#include "SceneGameFlowSystem.h"

#include "../ai/SceneEnemySpawnerSystem.h"
#include "../../../../../engine/scene/SceneDocument.h"
#include "../../../../../engine/scene/SceneEntityQuery.h"
#include "../../../../../engine/scene/SceneValidator.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <limits>
#include <unordered_set>
#include <utility>

namespace {
	std::vector<SceneSpawnPointKey> MilestoneSpawnPoints(const SceneDocument& document, const SceneComponent& director) {
		std::vector<SceneSpawnPointKey> points;
		for (uint64_t id : director.gameFlowOpeningSpawnerEntityIds) {
			const auto* owner = document.FindEntity(id);
			const auto* spawner = owner ? SceneEntityQuery::FindEnabledComponent(*owner, "EnemySpawner") : nullptr;
			if (!spawner || spawner->enemySpawnerSpawnPoints.empty()) points.push_back({id, 0});
			else for (const auto& point : spawner->enemySpawnerSpawnPoints)
				points.push_back({id, point.pointId});
		}
		return points;
	}

	const SceneComponent* FindDirector(const SceneDocument& document, uint64_t& entityId) {
		const SceneComponent* found = nullptr;
		entityId = 0;
		for (const SceneEntity& entity : document.GetEntities()) {
			const SceneComponent* component = SceneEntityQuery::FindEnabledComponent(entity, "GameFlowDirector");
			if (!component) continue;
			if (found) return nullptr;
			found = component;
			entityId = entity.id;
		}
		return found;
	}

	int CalculateRemainingEnemies(
		const SceneComponent& director,
		const SceneEnemySpawnerSystem& spawnerSystem,
		int phaseIndex,
		const std::vector<uint64_t>& activeWaveGenerations
	) {
		if (phaseIndex < 0 || phaseIndex >= static_cast<int>(director.gameFlowPhases.size())) return 0;
		const SceneGameFlowPhase& phase = director.gameFlowPhases[phaseIndex];
		long long remaining = 0;
		for (size_t index = 0; index < phase.waves.size(); ++index) {
			const SceneGameFlowWave& wave = phase.waves[index];
			int waveRemaining = wave.count;
			if (index < activeWaveGenerations.size()) {
				const SceneEnemySpawnerSystem::FiniteWaveStatus status = spawnerSystem.GetFiniteWaveStatus({wave.spawnerEntityId, wave.spawnPointId});
				if (status.generation == activeWaveGenerations[index]) {
					const int defeated = (std::clamp)(status.activatedCount - status.activeCount, 0, (std::max)(status.requestedCount, 0));
					waveRemaining = (std::max)(status.requestedCount - defeated, 0);
				}
			}
			remaining += waveRemaining;
		}
		return static_cast<int>((std::min)(remaining, static_cast<long long>((std::numeric_limits<int>::max)())));
	}
}

void SceneGameFlowSystem::Fail(ScenePreparationDiagnosticCode code, const std::string& detail) {
	state_ = SceneGameFlowState::Faulted;
	timerRunning_ = false;
	gameplayAllowed_ = false;
	if (diagnostic_.code == ScenePreparationDiagnosticCode::None)
		diagnostic_ = {code, documentGeneration_, directorEntityId_, ++diagnosticSerial_, detail};
}

SceneGameFlowResult SceneGameFlowSystem::Update(SceneDocument& document, SceneEnemySpawnerSystem& spawnerSystem, float deltaTime, bool finalize, uint64_t instance) {
	if (documentGeneration_ != 0 && documentGeneration_ != document.GetContentGeneration()) Clear();
	documentGeneration_ = document.GetContentGeneration();
	SceneGameFlowResult result;
	uint64_t foundDirectorId = 0;
	const SceneComponent* director = FindDirector(document, foundDirectorId);
	if (!director) {
		if (foundDirectorId || directorEntityId_) {
			if (!directorEntityId_) directorEntityId_ = foundDirectorId;
			Fail(ScenePreparationDiagnosticCode::InvalidReference, "FlowPreparation:InvalidReference");
			for (const auto id : activeSpawnPoints_) spawnerSystem.StopFiniteWave(id);
			result.gameplayAllowed = false;
			result.diagnostic = diagnostic_;
		} else Clear();
		return result;
	}
	result.hasDirector = true;
	if (directorEntityId_ != foundDirectorId) {
		Clear();
		documentGeneration_ = document.GetContentGeneration();
		directorEntityId_ = foundDirectorId;
	}
	if (!director->gameFlowAutoStart && state_ == SceneGameFlowState::Inactive) {
		result.gameplayAllowed = gameplayAllowed_ = false;
		return result;
	}
	if (state_ == SceneGameFlowState::Inactive) killMilestones_ = director->gameFlowProgressionMode == "KillMilestones";
	const float elapsed = std::isfinite(deltaTime) ? (std::max)(deltaTime, 0.0f) : 0.0f;
	if (killMilestones_) return UpdateKillMilestones(document, *director, spawnerSystem, elapsed, finalize, instance);
	const bool briefingFirst = director->gameFlowStartSequence == "BriefingSpawnCountdown";
	const uint64_t introId = director->gameFlowIntroTextEntityId ? director->gameFlowIntroTextEntityId : director->gameFlowCountdownTextEntityId;
	bool enteredState = false;
	if (state_ == SceneGameFlowState::Inactive) state_ = SceneGameFlowState::Preflight;
	if (state_ == SceneGameFlowState::Preflight) {
		ScenePreparationDiagnostic diagnostic;
		if (!Preflight(document, foundDirectorId, diagnostic)) Fail(diagnostic.code, diagnostic.detail);
		else {
			stateElapsedSeconds_ = 0.0f;
			enteredState = true;
			if (briefingFirst) {
				state_ = SceneGameFlowState::Briefing;
				result.motionRequests.push_back({introId, {}, SceneGameFlowMotionRequestType::Reset});
				if (!director->gameFlowIntroMotionClipId.empty()) result.motionRequests.push_back({introId, director->gameFlowIntroMotionClipId});
			} else {
				BeginCountdown(*director, result);
			}
		}
	}
	// 新状態へ入ったFrameは時刻0を表示し、長いdeltaを次状態へ繰り越さない。
	if (!finalize && !enteredState) stateElapsedSeconds_ = static_cast<float>((std::min)(
		static_cast<double>(stateElapsedSeconds_) + elapsed, static_cast<double>((std::numeric_limits<float>::max)())));
	if (!finalize && timerRunning_) elapsedSeconds_ += elapsed;

	// 待機中の世代/個体破損はCountdown中も検知する。準備済みを再生成で補わない。
	if (preparedFirstWave_ && phaseIndex_ == 0 && (state_ == SceneGameFlowState::PreparingFirstWave ||
		state_ == SceneGameFlowState::Countdown || state_ == SceneGameFlowState::StartCue)) {
		if (director->gameFlowPhases.empty() || activeSpawnPoints_.size() != director->gameFlowPhases.front().waves.size())
			Fail(ScenePreparationDiagnosticCode::WaveMismatch, "FlowPreparation:WaveMismatch");
		else for (size_t index = 0; index < activeSpawnPoints_.size(); ++index) {
			const auto& wave = director->gameFlowPhases.front().waves[index];
			const auto status = spawnerSystem.GetFiniteWaveStatus(activeSpawnPoints_[index]);
			if (status.state == SceneEnemySpawnerSystem::FiniteWaveState::Failed)
				Fail(ScenePreparationDiagnosticCode::SpawnFailed, "FlowPreparation:SpawnFailed " + status.diagnostic);
			else if (SceneSpawnPointKey{wave.spawnerEntityId, wave.spawnPointId} != activeSpawnPoints_[index] || status.generation != activeWaveGenerations_[index] ||
				status.requestedCount != wave.count || status.state != SceneEnemySpawnerSystem::FiniteWaveState::Running)
				Fail(ScenePreparationDiagnosticCode::WaveMismatch, "FlowPreparation:WaveMismatch");
		}
	}
	if (!enteredState && state_ == SceneGameFlowState::Briefing && stateElapsedSeconds_ >= director->gameFlowIntroSeconds) {
		result.motionRequests.push_back({introId, {}, SceneGameFlowMotionRequestType::Reset});
		state_ = SceneGameFlowState::PreparingFirstWave;
		stateElapsedSeconds_ = 0.0f;
		BeginPhaseWaves(*director, result, true);
		preparedFirstWave_ = true;
	} else if (!enteredState && state_ == SceneGameFlowState::PreparingFirstWave) {
		bool ready = !activeSpawnPoints_.empty();
		for (const auto id : activeSpawnPoints_) ready &= spawnerSystem.GetFiniteWaveStatus(id).preparationReady;
		if (ready) BeginCountdown(*director, result);
	} else if (!enteredState && state_ == SceneGameFlowState::Countdown) {
		AdvanceCountdown(*director, result);
	} else if (!enteredState && state_ == SceneGameFlowState::StartCue && stateElapsedSeconds_ >= director->gameFlowStartCueSeconds) {
		state_ = SceneGameFlowState::PhaseActive;
		stateElapsedSeconds_ = 0.0f;
		timerRunning_ = true;
		EnterPhase(document, *director, result);
		if (!finalize && state_ == SceneGameFlowState::PhaseActive) {
			result.startedDirectorEntityId = directorEntityId_;
			result.startedDocumentGeneration = documentGeneration_;
		}
	} else if (finalize && state_ == SceneGameFlowState::PhaseActive) {
		bool complete = !activeWaveGenerations_.empty();
		for (size_t index = 0; index < activeWaveGenerations_.size(); ++index) {
			const auto status = spawnerSystem.GetFiniteWaveStatus(activeSpawnPoints_[index]);
			if (status.state == SceneEnemySpawnerSystem::FiniteWaveState::Failed)
				Fail(ScenePreparationDiagnosticCode::SpawnFailed, "FlowPreparation:SpawnFailed " + status.diagnostic);
			else if (status.generation != activeWaveGenerations_[index] || status.state == SceneEnemySpawnerSystem::FiniteWaveState::Idle)
				Fail(ScenePreparationDiagnosticCode::WaveMismatch, "FlowPreparation:WaveMismatch");
			complete &= status.state == SceneEnemySpawnerSystem::FiniteWaveState::Complete;
		}
		if (state_ != SceneGameFlowState::Faulted && complete) {
			++phaseIndex_;
			stateElapsedSeconds_ = 0.0f;
			if (phaseIndex_ >= static_cast<int>(director->gameFlowPhases.size())) { state_ = SceneGameFlowState::ResultDelay; timerRunning_ = false; }
			else if (director->gameFlowUpgradeSelectionPanelEntityId && !director->gameFlowPhases[phaseIndex_ - 1].upgradePool.empty()) {
				state_ = SceneGameFlowState::UpgradeSelection; timerRunning_ = false;
				upgradeToken_ = {instance, documentGeneration_, directorEntityId_, ++nextSelectionSerial_, director->gameFlowPhases[phaseIndex_ - 1].id};
				upgradePanel_ = director->gameFlowUpgradeSelectionPanelEntityId;
				upgradePool_ = director->gameFlowPhases[phaseIndex_ - 1].upgradePool;
			} else state_ = SceneGameFlowState::PhaseGap;
		}
	} else if (finalize && state_ == SceneGameFlowState::PhaseGap && stateElapsedSeconds_ >= director->gameFlowInterPhaseDelaySeconds) {
		state_ = SceneGameFlowState::PhaseActive;
		stateElapsedSeconds_ = 0.0f;
		EnterPhase(document, *director, result);
	} else if (finalize && state_ == SceneGameFlowState::ResultDelay && stateElapsedSeconds_ >= director->gameFlowResultRevealDelaySeconds) {
		state_ = SceneGameFlowState::Result;
		result.entityRequests.push_back({director->gameFlowResultRootEntityId, true});
		result.motionRequests.push_back({director->gameFlowResultTimeTextEntityId, director->gameFlowResultMotionClipId});
	}
	gameplayAllowed_ = state_ == SceneGameFlowState::PhaseActive || state_ == SceneGameFlowState::PhaseGap;
	result.gameplayAllowed = gameplayAllowed_;
	if (state_ == SceneGameFlowState::PreparingFirstWave) result.preparationSpawnPoints = activeSpawnPoints_;
	if (state_ == SceneGameFlowState::Faulted) {
		for (const auto id : activeSpawnPoints_) spawnerSystem.StopFiniteWave(id);
		result.diagnostic = diagnostic_;
	}
	const auto addText = [&result](uint64_t entityId, std::string text) {
		if (entityId) result.textRequests.push_back({entityId, std::move(text)});
	};
	if (briefingFirst && introId != director->gameFlowCountdownTextEntityId)
		addText(introId, state_ == SceneGameFlowState::Briefing ? director->gameFlowIntroText : std::string{});
	if (state_ == SceneGameFlowState::Briefing) addText(director->gameFlowCountdownTextEntityId, introId == director->gameFlowCountdownTextEntityId ? director->gameFlowIntroText : std::string{});
	else if (state_ == SceneGameFlowState::Countdown) addText(director->gameFlowCountdownTextEntityId, std::to_string(countdownValue_));
	else if (state_ == SceneGameFlowState::StartCue) addText(director->gameFlowCountdownTextEntityId, director->gameFlowStartCueText);
	else addText(director->gameFlowCountdownTextEntityId, {});
	if (state_ == SceneGameFlowState::PhaseActive || state_ == SceneGameFlowState::PhaseGap || state_ == SceneGameFlowState::UpgradeSelection || state_ == SceneGameFlowState::ResultDelay) {
		const int labelIndex = state_ == SceneGameFlowState::PhaseActive ? phaseIndex_ : phaseIndex_ - 1;
		addText(director->gameFlowPhaseTextEntityId, labelIndex >= 0 && labelIndex < static_cast<int>(director->gameFlowPhases.size()) ? director->gameFlowPhases[labelIndex].label : std::string{});
		addText(director->gameFlowTimerTextEntityId, director->gameFlowTimerPrefix +
			FormatHudTimer(elapsedSeconds_, director->gameFlowTimerDisplayStepSeconds));
	} else {
		addText(director->gameFlowPhaseTextEntityId, {});
		addText(director->gameFlowTimerTextEntityId, {});
	}
	if (state_ == SceneGameFlowState::PhaseActive)
		addText(director->gameFlowRemainingTextEntityId, director->gameFlowRemainingPrefix + std::to_string(CalculateRemainingEnemies(*director, spawnerSystem, phaseIndex_, activeWaveGenerations_)));
	else if (state_ == SceneGameFlowState::PhaseGap || state_ == SceneGameFlowState::UpgradeSelection || state_ == SceneGameFlowState::ResultDelay)
		addText(director->gameFlowRemainingTextEntityId, director->gameFlowRemainingPrefix + "0");
	else addText(director->gameFlowRemainingTextEntityId, {});
	if (state_ == SceneGameFlowState::Result) addText(director->gameFlowResultTimeTextEntityId, director->gameFlowResultPrefix + FormatTimer(elapsedSeconds_, true));
	return result;
}

void SceneGameFlowSystem::BeginCountdown(const SceneComponent& director, SceneGameFlowResult& result) {
	state_ = SceneGameFlowState::Countdown;
	stateElapsedSeconds_ = 0.0f;
	countdownValue_ = director.gameFlowCountdownStart;
	result.motionRequests.push_back({director.gameFlowCountdownTextEntityId, director.gameFlowCountdownMotionClipId});
}

void SceneGameFlowSystem::AdvanceCountdown(const SceneComponent& director, SceneGameFlowResult& result) {
	const double steps = static_cast<double>(stateElapsedSeconds_) / director.gameFlowCountdownStepSeconds;
	const int expected = steps >= director.gameFlowCountdownStart ? 0 : director.gameFlowCountdownStart - static_cast<int>(steps);
	while (countdownValue_ > expected) {
		--countdownValue_;
		if (countdownValue_ > 0) result.motionRequests.push_back({director.gameFlowCountdownTextEntityId, director.gameFlowCountdownMotionClipId});
	}
	if (countdownValue_ <= 0) {
		state_ = SceneGameFlowState::StartCue;
		stateElapsedSeconds_ = 0.0f;
		result.motionRequests.push_back({director.gameFlowCountdownTextEntityId, director.gameFlowCountdownMotionClipId});
	}
}

SceneGameFlowResult SceneGameFlowSystem::UpdateKillMilestones(SceneDocument& document, const SceneComponent& director,
	SceneEnemySpawnerSystem& spawnerSystem, float elapsed, bool finalize, uint64_t instance) {
	SceneGameFlowResult result;
	result.hasDirector = true;
	const bool distributed = director.gameFlowMilestoneSpawnPolicy == "DistributedOffscreen";
	if (distributed) result.distributedSpawn = SceneDistributedSpawnSettings{
		director.gameFlowMilestoneSpawnMinDistance, director.gameFlowMilestoneSpawnMaxDistance,
		director.gameFlowMilestoneConcurrentEnemyLimit};
	if (!finalize && timerRunning_) elapsedSeconds_ += elapsed;
	const bool openingCue = state_ == SceneGameFlowState::Countdown || state_ == SceneGameFlowState::StartCue;
	if (!finalize && (openingCue || state_ == SceneGameFlowState::ResultDelay)) stateElapsedSeconds_ += elapsed;
	if (state_ == SceneGameFlowState::Inactive) {
		ScenePreparationDiagnostic diagnostic;
		if (!Preflight(document, directorEntityId_, diagnostic)) Fail(diagnostic.code, diagnostic.detail);
		else {
			killsPerUpgrade_ = director.gameFlowKillsPerUpgrade;
			milestoneKillTarget_ = static_cast<uint64_t>(director.gameFlowClearKillCount);
			milestoneUpgradesDisabled_ = !director.gameFlowUpgradeSelectionPanelEntityId;
			milestonePickupMode_ = director.gameFlowMilestoneUpgradeMode == "Pickup";
			milestonePickupPrefab_ = director.gameFlowMilestoneUpgradePrefabPath;
			state_ = SceneGameFlowState::PreparingFirstWave;
			for (const auto point : MilestoneSpawnPoints(document, director)) {
				const auto resolved = ResolveEnemySpawnPoint(document, point);
				if (!resolved) {
					Fail(ScenePreparationDiagnosticCode::InvalidReference, "FlowPreparation:OpeningSpawner");
					break;
				}
				const uint64_t generation = nextGeneration_++;
				activeWaveGenerations_.push_back(generation);
				activeSpawnPoints_.push_back(point);
				const auto& settings = resolved->settings;
				result.waveRequests.push_back({point, generation, settings.milestoneTotalCount, true, settings.initialCount,
					distributed ? SceneFiniteSpawnRun::DistributedMilestones : SceneFiniteSpawnRun::OpeningMilestones});
			}
		}
	} else if (finalize && state_ == SceneGameFlowState::PhaseActive && kills_ >= milestoneKillTarget_) {
		// Runtimeが敗北を先に確定する。同じ更新でしきい値を越えても結果を優先する。
		state_ = SceneGameFlowState::ResultDelay;
		// 最終撃破と同じ更新の奇襲報酬だけ、既存の勝利演出中に表示できるようにする。
		std::erase_if(milestonePickupRights_, [&](const auto& right) {
			return !right.guaranteedDrop || right.milestone <= milestonePickupSerialBeforeBatch_;
		});
		stateElapsedSeconds_ = 0.0f;
		timerRunning_ = false;
		for (const auto id : activeSpawnPoints_) spawnerSystem.StopFiniteWave(id);
		if (distributed) spawnerSystem.CancelDistributedPreparation(document);
	}
	if (finalize && state_ == SceneGameFlowState::ResultDelay &&
		stateElapsedSeconds_ >= director.gameFlowResultRevealDelaySeconds) {
		state_ = SceneGameFlowState::Result;
		milestonePickupRights_.clear();
		if (director.gameFlowResultRootEntityId) result.entityRequests.push_back({director.gameFlowResultRootEntityId, true});
		if (director.gameFlowResultTimeTextEntityId && !director.gameFlowResultMotionClipId.empty())
			result.motionRequests.push_back({director.gameFlowResultTimeTextEntityId, director.gameFlowResultMotionClipId});
	} else if (openingCue || (state_ == SceneGameFlowState::PreparingFirstWave && result.waveRequests.empty()) ||
		(finalize && state_ == SceneGameFlowState::PhaseActive)) {
		bool openingReady = !activeSpawnPoints_.empty();
		for (size_t i = 0; i < activeSpawnPoints_.size(); ++i) {
			const auto id = activeSpawnPoints_[i];
			const auto status = spawnerSystem.GetFiniteWaveStatus(id);
			if (status.state == SceneEnemySpawnerSystem::FiniteWaveState::Failed) {
				Fail(ScenePreparationDiagnosticCode::SpawnFailed, "FlowPreparation:SpawnFailed " +
					std::to_string(id.spawnerEntityId) + " " + status.diagnostic);
			} else if (status.generation != activeWaveGenerations_[i] ||
				status.state == SceneEnemySpawnerSystem::FiniteWaveState::Idle) {
				Fail(ScenePreparationDiagnosticCode::WaveMismatch, "FlowPreparation:WaveMismatch " +
					std::to_string(id.spawnerEntityId) + "." + std::to_string(id.pointId));
			}
			if (!distributed || status.openingCount > 0) openingReady &= status.preparationReady;
		}
		if (openingCue && !openingReady && state_ != SceneGameFlowState::Faulted) {
			Fail(ScenePreparationDiagnosticCode::InstanceLost, "FlowPreparation:OpeningWaveLostBeforeStart");
		} else if (state_ == SceneGameFlowState::PreparingFirstWave && openingReady && !finalize) {
			BeginCountdown(director, result);
		} else if (state_ == SceneGameFlowState::Countdown && !finalize) {
			AdvanceCountdown(director, result);
		} else if (state_ == SceneGameFlowState::StartCue && !finalize && stateElapsedSeconds_ >= director.gameFlowStartCueSeconds) {
			// 表示だけの準備期間を終えたフレームに、入力・参加保留・Run時計をまとめて解放する。
			const auto* player = document.FindEntityByName("Player");
			milestonePlayerId_ = player ? player->id : 0;
			state_ = SceneGameFlowState::PhaseActive;
			stateElapsedSeconds_ = 0.0f;
			timerRunning_ = true;
			result.startedDirectorEntityId = directorEntityId_;
			result.startedDocumentGeneration = documentGeneration_;
		} else if (state_ == SceneGameFlowState::PhaseActive && finalize && !milestoneUpgradesDisabled_ && !milestonePickupMode_ &&
			regularKills_ / killsPerUpgrade_ > resolvedMilestones_) {
			state_ = SceneGameFlowState::UpgradeSelection;
			timerRunning_ = false;
			upgradeToken_ = {instance, documentGeneration_, directorEntityId_, ++nextSelectionSerial_, {}, resolvedMilestones_ + 1};
			upgradePanel_ = director.gameFlowUpgradeSelectionPanelEntityId;
			upgradePool_ = director.gameFlowMilestoneUpgradePool;
		}
	}
	if (state_ == SceneGameFlowState::PreparingFirstWave) result.preparationSpawnPoints = activeSpawnPoints_;
	if (state_ == SceneGameFlowState::Faulted) {
		result.waveRequests.clear();
		for (const auto id : activeSpawnPoints_) spawnerSystem.StopFiniteWave(id);
		if (distributed) spawnerSystem.CancelDistributedPreparation(document);
	}
	result.diagnostic = diagnostic_;
	result.gameplayAllowed = gameplayAllowed_ = state_ == SceneGameFlowState::PhaseActive;
	if (state_ == SceneGameFlowState::Countdown) {
		result.textRequests.push_back({director.gameFlowCountdownTextEntityId, std::to_string(countdownValue_)});
	} else if (state_ == SceneGameFlowState::StartCue) {
		result.textRequests.push_back({director.gameFlowCountdownTextEntityId, director.gameFlowStartCueText});
	}
	// 未出現分も含め、確定した全討伐をクリア目標から差し引く。
	const auto untilClear = GetRemainingMilestoneKills();
	if (GetMilestoneHudProgress()) {
		if (director.gameFlowPhaseTextEntityId)
			result.textRequests.push_back({director.gameFlowPhaseTextEntityId, "残り " + std::to_string(untilClear) + " 体"});
		if (director.gameFlowTimerTextEntityId)
			result.textRequests.push_back({director.gameFlowTimerTextEntityId, director.gameFlowTimerPrefix +
				FormatHudTimer(elapsedSeconds_, director.gameFlowTimerDisplayStepSeconds)});
	}
	if (gameplayAllowed_ && director.gameFlowRemainingTextEntityId && !milestoneUpgradesDisabled_ && !milestonePickupMode_) {
		const auto remaining = killsPerUpgrade_ - regularKills_ % killsPerUpgrade_;
		const auto text = remaining < untilClear ? "次の強化まで あと" + std::to_string(remaining) + "体" :
			"クリアまで あと" + std::to_string(untilClear) + "体";
		result.textRequests.push_back({director.gameFlowRemainingTextEntityId, text});
	}
	if (state_ == SceneGameFlowState::Result && director.gameFlowResultTimeTextEntityId)
		result.textRequests.push_back({director.gameFlowResultTimeTextEntityId,
			director.gameFlowResultPrefix + FormatTimer(elapsedSeconds_, true)});
	return result;
}

bool SceneGameFlowSystem::Preflight(const SceneDocument& document, uint64_t directorEntityId, ScenePreparationDiagnostic& diagnostic) const {
	const auto* entity = document.FindEntity(directorEntityId);
	const auto* director = entity ? SceneEntityQuery::FindEnabledComponent(*entity, "GameFlowDirector") : nullptr;
	if (!director) { diagnostic.code = ScenePreparationDiagnosticCode::InvalidReference; diagnostic.detail = "FlowPreparation:InvalidReference"; return false; }
	std::unordered_set<uint64_t> spawners;
	if (director->gameFlowProgressionMode == "KillMilestones") {
		if (director->gameFlowCountdownStart < 1 || director->gameFlowCountdownStart > 9 ||
			!std::isfinite(director->gameFlowCountdownStepSeconds) || director->gameFlowCountdownStepSeconds <= 0.0f ||
			!std::isfinite(director->gameFlowStartCueSeconds) || director->gameFlowStartCueSeconds < 0.0f) {
			diagnostic.code = ScenePreparationDiagnosticCode::InvalidSettings;
			diagnostic.detail = "FlowPreparation:InvalidSettings OpeningCountdown";
			return false;
		}
		const auto* countdown = document.FindEntity(director->gameFlowCountdownTextEntityId);
		const auto* motion = countdown ? SceneEntityQuery::FindEnabledComponent(*countdown, "TextMotion") : nullptr;
		if (!motion || !SceneEntityQuery::FindEnabledComponent(*countdown, "TextRenderer") ||
			!SceneEntityQuery::IsEntityActiveInHierarchy(document, *countdown) ||
			!std::any_of(motion->textMotionClips.begin(), motion->textMotionClips.end(),
				[&](const auto& clip) { return !clip.id.empty() && clip.id == director->gameFlowCountdownMotionClipId; })) {
			diagnostic.code = ScenePreparationDiagnosticCode::InvalidReference;
			diagnostic.detail = "FlowPreparation:InvalidReference OpeningCountdown";
			return false;
		}
		spawners.insert(director->gameFlowOpeningSpawnerEntityIds.begin(), director->gameFlowOpeningSpawnerEntityIds.end());
		const bool distributed = director->gameFlowMilestoneSpawnPolicy == "DistributedOffscreen";
		int64_t total = 0;
		int64_t openingTotal = 0;
		int largestGroup = 0;
		for (const auto point : MilestoneSpawnPoints(document, *director)) {
			const auto resolved = ResolveEnemySpawnPoint(document, point);
			const auto* spawner = resolved ? &resolved->settings : nullptr;
			const bool validCount = spawner && (distributed
				? spawner->milestoneTotalCount > 0 && spawner->milestoneTotalCount <= 6 &&
					spawner->milestoneTotalCount <= spawner->maxAlive &&
					(spawner->initialCount == 0 || spawner->initialCount == spawner->milestoneTotalCount)
				: spawner->initialCount > 0 && spawner->milestoneTotalCount >= spawner->initialCount);
			if (!validCount) {
				diagnostic.code = ScenePreparationDiagnosticCode::InvalidSettings;
				diagnostic.detail = "FlowPreparation:InvalidSettings MilestoneTotalCount " + std::to_string(point.spawnerEntityId);
				if (point.pointId) diagnostic.detail += " pointId=" + std::to_string(point.pointId);
				return false;
			}
			total += spawner->milestoneTotalCount;
			openingTotal += spawner->initialCount;
			largestGroup = (std::max)(largestGroup, spawner->milestoneTotalCount);
		}
		if (distributed && (director->gameFlowOpeningSpawnerEntityIds.size() != spawners.size() ||
			!std::isfinite(director->gameFlowMilestoneSpawnMinDistance) || !std::isfinite(director->gameFlowMilestoneSpawnMaxDistance) ||
			director->gameFlowMilestoneSpawnMinDistance <= 0.0f ||
			director->gameFlowMilestoneSpawnMaxDistance < director->gameFlowMilestoneSpawnMinDistance ||
			director->gameFlowMilestoneConcurrentEnemyLimit < largestGroup ||
			director->gameFlowMilestoneConcurrentEnemyLimit < openingTotal)) {
			diagnostic.code = ScenePreparationDiagnosticCode::InvalidSettings;
			diagnostic.detail = "FlowPreparation:InvalidSettings DistributedOffscreen";
			return false;
		}
		if (director->gameFlowClearKillCount <= 0 || total != director->gameFlowClearKillCount) {
			diagnostic.code = ScenePreparationDiagnosticCode::InvalidSettings;
			diagnostic.detail = "FlowPreparation:InvalidSettings ClearKillCount";
			return false;
		}
	} else {
		for (const auto& phase : director->gameFlowPhases) for (const auto& wave : phase.waves) spawners.insert(wave.spawnerEntityId);
	}
	std::vector<SceneValidationIssue> issues;
	SceneValidator::ValidateDocument(document, nullptr, {}, {}, issues);
	for (const auto& issue : issues) {
		if (issue.entityId == directorEntityId && issue.message.starts_with("UpgradeSelection:")) {
			diagnostic.code = ScenePreparationDiagnosticCode::InvalidReference; diagnostic.detail = issue.message; return false;
		}
		const bool flowIssue = issue.entityId == directorEntityId && issue.message.starts_with("FlowPreparation:");
		const bool spawnIssue = spawners.contains(issue.entityId) && issue.message.starts_with("SpawnPreparation:");
		if (!flowIssue && !spawnIssue) continue;
		diagnostic.code = ScenePreparationDiagnosticCode::InvalidReference;
		if (issue.message.find("InvalidSettings") != std::string::npos) diagnostic.code = ScenePreparationDiagnosticCode::InvalidSettings;
		else if (issue.message.find("CapacityExceeded") != std::string::npos) diagnostic.code = ScenePreparationDiagnosticCode::CapacityExceeded;
		else if (issue.message.find("UnsupportedPrefab") != std::string::npos) diagnostic.code = ScenePreparationDiagnosticCode::UnsupportedPrefab;
		diagnostic.detail = flowIssue ? issue.message : "FlowPreparation:SpawnFailed " + issue.message;
		return false;
	}
	return true;
}

void SceneGameFlowSystem::BeginPhaseWaves(const SceneComponent& director, SceneGameFlowResult& result, bool holdUntilGameplay) {
	if (phaseIndex_ < 0 || phaseIndex_ >= static_cast<int>(director.gameFlowPhases.size())) {
		Fail(ScenePreparationDiagnosticCode::InvalidReference, "FlowPreparation:InvalidPhase");
		return;
	}
	activeWaveGenerations_.clear();
	activeSpawnPoints_.clear();
	for (const auto& wave : director.gameFlowPhases[phaseIndex_].waves) {
		const uint64_t generation = nextGeneration_++;
		activeWaveGenerations_.push_back(generation);
		activeSpawnPoints_.push_back({wave.spawnerEntityId, wave.spawnPointId});
		result.waveRequests.push_back({{wave.spawnerEntityId, wave.spawnPointId}, generation, wave.count, holdUntilGameplay});
	}
}

void SceneGameFlowSystem::EnterPhase(const SceneDocument&, const SceneComponent& director, SceneGameFlowResult& result) {
	result.motionRequests.push_back({director.gameFlowPhaseTextEntityId, director.gameFlowPhaseMotionClipId});
	// 初回準備済みの世代を引継ぐ。後続Phaseと旧方式だけがここでWaveを開始する。
	if (!preparedFirstWave_ || phaseIndex_ != 0) BeginPhaseWaves(director, result, false);
}

std::string SceneGameFlowSystem::FormatTimer(double seconds, bool centiseconds) {
	const double clamped = (std::min)(seconds, 5999.99);
	const int minutes = static_cast<int>(clamped / 60.0);
	const double remainder = clamped - minutes * 60.0;
	char buffer[32]{};
	if (centiseconds) std::snprintf(buffer, sizeof(buffer), "%02d:%05.2f", minutes, remainder);
	else std::snprintf(buffer, sizeof(buffer), "%02d:%04.1f", minutes, remainder);
	return buffer;
}

std::string SceneGameFlowSystem::FormatHudTimer(double elapsedSeconds, float displayStepSeconds) {
	const double displayed = std::floor(elapsedSeconds / displayStepSeconds) * displayStepSeconds;
	if (displayStepSeconds < 1.0f) return FormatTimer(displayed, false);
	// 切り捨てた整数から分秒を分け、59秒台の丸めで60秒と表示されるのを防ぐ。
	const int wholeSeconds = static_cast<int>(std::clamp(displayed, 0.0, 5999.0));
	char buffer[32]{};
	std::snprintf(buffer, sizeof(buffer), "%02d:%02d", wholeSeconds / 60, wholeSeconds % 60);
	return buffer;
}

bool SceneGameFlowSystem::MatchesUpgrade(const SceneDocument& document, const SceneUpgradeToken& token) const {
	if (!IsAwaitingUpgrade() || token != upgradeToken_ || !token.instance || token.generation != document.GetContentGeneration()) return false;
	const auto* entity = document.FindEntity(directorEntityId_);
	const auto* director = entity ? SceneEntityQuery::FindEnabledComponent(*entity, "GameFlowDirector") : nullptr;
	if (!director || !SceneEntityQuery::IsEntityActiveInHierarchy(document, *entity) ||
		director->gameFlowUpgradeSelectionPanelEntityId != upgradePanel_) return false;
	if (token.killMilestone) return killMilestones_ && director->gameFlowProgressionMode == "KillMilestones" &&
		(director->gameFlowMilestoneUpgradeMode == "Pickup") == milestonePickupMode_ &&
		director->gameFlowKillsPerUpgrade == killsPerUpgrade_ && director->gameFlowMilestoneUpgradePool == upgradePool_;
	if (phaseIndex_ <= 0 || phaseIndex_ >= static_cast<int>(director->gameFlowPhases.size())) return false;
	const auto& phase = director->gameFlowPhases[phaseIndex_ - 1];
	return director->gameFlowUpgradeSelectionPanelEntityId == upgradePanel_ && phase.id == token.clearedPhaseId && phase.upgradePool == upgradePool_;
}
bool SceneGameFlowSystem::ResumeAfterUpgrade(const SceneUpgradeToken& token) {
	if (!IsAwaitingUpgrade() || token != upgradeToken_) return false;
	if (token.killMilestone) {
		if (milestonePickupMode_ && std::none_of(milestonePickupRights_.begin(), milestonePickupRights_.end(), [&](const auto& right) {
			return right.milestone == token.killMilestone && right.state == SceneMilestonePickupState::Consumed;
		})) return false;
		if (!milestonePickupMode_) resolvedMilestones_ = token.killMilestone;
		if (!milestonePickupMode_ && resolvedMilestones_ < regularKills_ / killsPerUpgrade_) {
			upgradeToken_.killMilestone = resolvedMilestones_ + 1;
			upgradeToken_.selectionSerial = ++nextSelectionSerial_;
			return true;
		}
	}
	state_ = token.killMilestone ? SceneGameFlowState::PhaseActive : SceneGameFlowState::PhaseGap;
	stateElapsedSeconds_ = 0; timerRunning_ = true; gameplayAllowed_ = true;
	upgradeToken_ = {}; upgradePanel_ = 0; upgradePool_.clear(); return true;
}

bool SceneGameFlowSystem::RecordKill(uint64_t enemyRoot, uint64_t activation, const Vector3& deathPosition,
	bool guaranteedDrop, bool countsTowardClear) {
	if (!killMilestones_ || !IsPhaseActive() || !enemyRoot) return false;
	const bool count = countsTowardClear && kills_ < milestoneKillTarget_;
	const bool canDrop = milestonePickupMode_ && !milestoneUpgradesDisabled_;
	if (!count && !(guaranteedDrop && canDrop)) return false;
	auto [last, inserted] = lastKillActivations_.try_emplace(enemyRoot, activation);
	if (!inserted && activation <= last->second) return false;
	last->second = activation;
	if (count) ++kills_;
	if (count && !guaranteedDrop) ++regularKills_;
	if (canDrop) {
		if (guaranteedDrop) {
			// 取得権の通番を通常の節目から分離し、同じ更新の両報酬も別々に追跡する。
			milestonePickupRights_.push_back({++nextMilestonePickupSerial_, deathPosition,
				SceneMilestonePickupState::Pending, true});
		} else if (count && kills_ < milestoneKillTarget_ && regularKills_ % killsPerUpgrade_ == 0) {
			milestonePickupRights_.push_back({++nextMilestonePickupSerial_, deathPosition});
		}
	}
	return true;
}

std::optional<SceneMilestoneHudProgress> SceneGameFlowSystem::GetMilestoneHudProgress() const {
	if (!killMilestones_ || milestoneKillTarget_ == 0 ||
		(!IsPhaseActive() && !IsAwaitingUpgrade() && state_ != SceneGameFlowState::ResultDelay)) return std::nullopt;
	return SceneMilestoneHudProgress{milestoneKillTarget_, GetRemainingMilestoneKills(), static_cast<uint64_t>(killsPerUpgrade_)};
}

std::optional<uint64_t> SceneGameFlowSystem::RemainingToNextMilestonePickup() const {
	if (!milestonePickupMode_ || milestoneUpgradesDisabled_ || !HoldsCombatEffects()) return std::nullopt;
	const auto remaining = killsPerUpgrade_ - regularKills_ % killsPerUpgrade_;
	return remaining < GetRemainingMilestoneKills() ? std::optional<uint64_t>(remaining) : std::nullopt;
}

void SceneGameFlowSystem::SetMilestonePickupPlaced(uint64_t milestone, bool placed) {
	for (auto& right : milestonePickupRights_) {
		if (right.milestone != milestone) continue;
		if (placed && right.state == SceneMilestonePickupState::Pending) right.state = SceneMilestonePickupState::OnGround;
		if (!placed && right.state == SceneMilestonePickupState::OnGround) right.state = SceneMilestonePickupState::Pending;
		return;
	}
}

bool SceneGameFlowSystem::BeginMilestonePickup(const SceneDocument& document, uint64_t instance, uint64_t milestone) {
	if (!milestonePickupMode_ || milestoneUpgradesDisabled_ || !IsPhaseActive() || !GetRemainingMilestoneKills() ||
		!instance || document.GetContentGeneration() != documentGeneration_) return false;
	const auto* root = document.FindEntity(directorEntityId_);
	const auto* director = root ? SceneEntityQuery::FindEnabledComponent(*root, "GameFlowDirector") : nullptr;
	if (!director || !SceneEntityQuery::IsEntityActiveInHierarchy(document, *root) || !director->gameFlowUpgradeSelectionPanelEntityId)
		return false;
	for (auto& right : milestonePickupRights_) {
		if (right.milestone != milestone || right.state != SceneMilestonePickupState::OnGround) continue;
		right.state = SceneMilestonePickupState::Selecting;
		upgradeToken_ = {instance, documentGeneration_, directorEntityId_, ++nextSelectionSerial_, {}, milestone};
		upgradePanel_ = director->gameFlowUpgradeSelectionPanelEntityId;
		upgradePool_ = director->gameFlowMilestoneUpgradePool;
		state_ = SceneGameFlowState::UpgradeSelection;
		timerRunning_ = gameplayAllowed_ = false;
		return true;
	}
	return false;
}

void SceneGameFlowSystem::CommitMilestonePickup(const SceneUpgradeToken& token) {
	if (!milestonePickupMode_ || !IsAwaitingUpgrade() || token != upgradeToken_) return;
	for (auto& right : milestonePickupRights_)
		if (right.milestone == token.killMilestone && right.state == SceneMilestonePickupState::Selecting)
			right.state = SceneMilestonePickupState::Consumed;
}

void SceneGameFlowSystem::EndCombatOnDefeat() {
	if (!killMilestones_) return;
	if (!terminalDefeatDrop_) {
		std::erase_if(milestonePickupRights_, [&](const auto& right) {
			return !right.guaranteedDrop || right.milestone <= milestonePickupSerialBeforeBatch_;
		});
		terminalDefeatDrop_ = !milestonePickupRights_.empty();
	}
	upgradeToken_ = {};
	upgradePanel_ = 0;
	upgradePool_.clear();
	milestoneUpgradesDisabled_ = true;
	timerRunning_ = false;
	gameplayAllowed_ = false;
	state_ = SceneGameFlowState::Inactive;
}

void SceneGameFlowSystem::FailUpgrade(const std::string& issue) {
	if (!killMilestones_) {
		Fail(ScenePreparationDiagnosticCode::InvalidReference, issue);
		return;
	}
	if (milestonePickupMode_) {
		for (auto& right : milestonePickupRights_)
			if (right.milestone == upgradeToken_.killMilestone && right.state == SceneMilestonePickupState::Selecting)
				right.state = SceneMilestonePickupState::OnGround;
	} else milestoneUpgradesDisabled_ = true;
	upgradeToken_ = {};
	upgradePanel_ = 0;
	upgradePool_.clear();
	state_ = SceneGameFlowState::PhaseActive;
	timerRunning_ = gameplayAllowed_ = true;
	diagnostic_ = {ScenePreparationDiagnosticCode::InvalidReference, documentGeneration_, directorEntityId_,
		++diagnosticSerial_, issue};
}

void SceneGameFlowSystem::Clear() {
	upgradeToken_ = {}; upgradePanel_ = 0; upgradePool_.clear();
	state_ = SceneGameFlowState::Inactive;
	directorEntityId_ = 0;
	phaseIndex_ = 0;
	countdownValue_ = 0;
	nextGeneration_ = 1;
	activeWaveGenerations_.clear();
	activeSpawnPoints_.clear();
	preparedFirstWave_ = false;
	documentGeneration_ = 0;
	diagnostic_ = {};
	elapsedSeconds_ = 0.0;
	stateElapsedSeconds_ = 0.0f;
	timerRunning_ = false;
	gameplayAllowed_ = true;
	killMilestones_ = milestoneUpgradesDisabled_ = false;
	kills_ = regularKills_ = resolvedMilestones_ = milestonePlayerId_ = milestoneKillTarget_ = 0;
	nextMilestonePickupSerial_ = milestonePickupSerialBeforeBatch_ = 0;
	terminalDefeatDrop_ = false;
	killsPerUpgrade_ = 1;
	lastKillActivations_.clear();
	milestonePickupMode_ = false;
	milestonePickupPrefab_.clear();
	milestonePickupRights_.clear();
	// 診断serialは同じRuntimeScene内の再開始でも単調に保つ。
}
