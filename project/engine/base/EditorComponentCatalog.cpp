// 役割: Scene／Prefabで共有するComponent Catalogと既存候補順を定義する。
#include "EditorComponentCatalog.h"

#include <algorithm>
#include <array>

namespace {
	constexpr uint8_t SceneContext =
		static_cast<uint8_t>(EditorComponentContext::Scene);
	constexpr uint8_t PrefabContext =
		static_cast<uint8_t>(EditorComponentContext::Prefab);
	constexpr uint8_t SceneAndPrefabContext = SceneContext | PrefabContext;
	constexpr std::array<EditorComponentTag, 15> kTags = {{
		EditorComponentTag::TwoD,
		EditorComponentTag::ThreeD,
		EditorComponentTag::UI,
		EditorComponentTag::Camera,
		EditorComponentTag::Physics,
		EditorComponentTag::Collision,
		EditorComponentTag::Combat,
		EditorComponentTag::Player,
		EditorComponentTag::Enemy,
		EditorComponentTag::Animation,
		EditorComponentTag::Event,
		EditorComponentTag::Spawn,
		EditorComponentTag::Reference,
		EditorComponentTag::PostEffect,
		EditorComponentTag::Prefab
	}};

	constexpr std::array<EditorComponentDefinition, 58> kDefinitions = {{
		{
			"GameFlowDirector", "ゲーム進行", "Game Flow Director",
			"Phase進行または討伐数による強化を設定します。討伐方式では開幕準備後にカウントダウンと開始の合図を出します。「参照・計測・結果」でカウントダウンの文字と演出を指定し、登録したスポーナーの総討伐枠をクリアに必要な討伐数と揃えます。「視野外で分散出現」では地点の初期数を0またはその地点の総討伐枠にします。初期数0の群は戦闘中、各出現点がプレイヤーから指定のXZ距離内かつ主カメラの視野外にあるときに出現します。全体の同時出現上限には準備中の枠も含みます。\n討伐強化は既定で即時三択です。「金平糖を拾得」に切り替える場合はドロップPrefab、強化選択Panel、候補プールを指定し、PlayerのEventTriggerにGameplayのF押下で『金平糖の拾得を要求』だけを登録します。強化に必要な討伐数の間隔で金平糖が落ち、Fで拾うと三択を開きます。設定後に「開始設定を確認」を押してください。"
			"\n「エディター→敵→奇襲地点」またはHierarchyの「＋→奇襲地点」でゲーム進行と地点を選びます。敵Prefabを選び、Sceneで入口と敵の足元を同じ床に置きます。床が一つなら自動、階が重なれば「奇襲が発動する床」を指定します。印を選びWで移動、Eで向き、入口はRで幅・高さ。数値のXYZはワールド座標、0度は+Zです。「適用」後にSceneを保存します。旧参照は「旧参照を座標へ変換」でその行のみ切り替えられ、元のEntityは残ります。確定ドロップの敵には金平糖の設定も確認してください。",
			"Configures phased progression or kill milestones. In Kill Milestones, the countdown and start cue follow opening preparation. Assign Countdown Text and Countdown Motion in References, Timer and Result. Set Kills to Clear to the sum of Total Kill Slots on the assigned spawners. In Distributed Offscreen, set each spawner's Initial Count to zero or its full Total Kill Slots. Groups with zero initial enemies appear during combat when all spawn points are within the player's configured XZ distance range and outside the main camera view. The Concurrent Enemy Limit includes reserved slots.\nMilestone upgrades default to Immediate Choices. For Collect Pickup, assign the drop prefab, Upgrade Selection panel, and upgrade pool. On the Player EventTrigger, bind Gameplay / On Key Pressed / F to Request Milestone Upgrade Pickup alone. A pickup drops at each Kills per Upgrade interval and opens the choices when collected with F. Use Check Start Settings after setup."
			"\nOpen Editors > Enemy > Ambush sites or Hierarchy > + > Ambush sites. Choose the director, site and enemy prefab. Place the entrance and feet on the same floor. A unique floor is automatic. Select the trigger floor where levels overlap. Select a marker, use W to move, E to turn and R to resize the entrance. XYZ is in world space and zero degrees faces +Z. Apply, then save the scene. Convert legacy markers to coordinates to change only that row and keep both original entities. Set up Collect Pickup for guaranteed rewards.",
			EditorComponentCategory::EventAndFlow,
			SceneContext, 43, -1, "",
			EditorComponentTagBit(EditorComponentTag::Event) | EditorComponentTagBit(EditorComponentTag::Spawn)
		},

		{
			"UICanvas", "UI画面", "UI Canvas",
			"制作画面の文字・画像・位置を表示領域いっぱいに拡縮します。SceneのInspectorで「UI編集Sceneで開く」を押すと、このUI画面を編集表示できます。",
			"Stretches the authored text, images and positions to fill the view. Use Open in UI Editing Scene from the Scene Inspector to preview this canvas.",
			EditorComponentCategory::Rendering,
			SceneAndPrefabContext, 41, 41, "",
			EditorComponentTagBit(EditorComponentTag::UI) | EditorComponentTagBit(EditorComponentTag::TwoD)
		},
		{
			"UITransform", "UI配置", "UI Layout",
			"親の枠を基準に位置・表示枠・基点を編集します。Sceneの画像は「UI編集Sceneで開く」で所属UI画面に移動できます。",
			"Edits position, bounds and pivot relative to the parent UI bounds. For a scene image, Open in UI Editing Scene takes you to its canvas.",
			EditorComponentCategory::Rendering,
			SceneAndPrefabContext, 42, 42, "",
			EditorComponentTagBit(EditorComponentTag::UI) | EditorComponentTagBit(EditorComponentTag::TwoD)
		},
		{
			"MeshRenderer", "3Dモデル表示", "Mesh Renderer",
			"3Dモデルと材質を表示します。対応する剛体モデルはProjectから破片素材を作成し、元モデルと同じカメラで組み戻しと破壊を試写できます。『飛散初速倍率』は再分割せずに試写・保存でき、1.0が従来値です。別名で保存した素材はこのモデルの『破片素材』で選びます。武器には全モデルを分割した素材を使用します。",
			"Displays a 3D model and its materials. For a supported rigid model, create a fracture asset from Project and preview reassembly and breakup with the same camera. Preview and save Scatter Speed without splitting again. 1.0 keeps the original speed. Save the asset under a new name and assign it to Fracture Asset on this mesh. Use a whole-model fracture for weapons.",
			EditorComponentCategory::Rendering,
			SceneAndPrefabContext, 0, 0, "",
			EditorComponentTagBit(EditorComponentTag::ThreeD) |
			EditorComponentTagBit(EditorComponentTag::Prefab)
		},
		{
			"Environment", "環境", "Environment",
			"Skyboxと環境反射の設定を保持します。",
			"Stores skybox and environment reflection settings.",
			EditorComponentCategory::World,
			SceneContext, 1, -1, "",
			EditorComponentTagBit(EditorComponentTag::ThreeD)
		},
		{
			"SpriteRenderer", "2D画像表示", "Sprite Renderer",
			"画像を2D空間または画面上へ表示します。UI配置を持つSceneの画像は「UI編集Sceneで開く」で所属UI画面に移動し、選択した画像をWで移動、Rで拡縮できます。",
			"Displays an image in 2D space or on screen. For a scene image with UI Layout, Open in UI Editing Scene selects it on its canvas. Use W to move and R to scale.",
			EditorComponentCategory::Rendering,
			SceneAndPrefabContext, 2, 38, "",
			EditorComponentTagBit(EditorComponentTag::TwoD) |
			EditorComponentTagBit(EditorComponentTag::UI)
		},
		{
			"TextRenderer", "文字表示", "Text Renderer",
			"日本語を含む文字を画面またはScene内へ表示します。フォント欄から同梱書体を選ぶか、システム書体名を入力します。TTFをresources/fontに追加してEditorを再起動すると、書体名を選べます。Fira Monoで日本語を含む文字欄はNoto Sans JPで表示します。『輪郭』を有効にして色と幅を文字ごとに設定します。幅は文字画像上のピクセル単位で、小数も指定できます。UI配置の枠は選んだ書体で折返しと収まりを確認してください。",
			"Displays text, including Japanese, on screen or in the scene. Select a bundled font or enter a system font family. To add a family, place its TTF in resources/font and restart the editor. Text set to Fira Mono that contains Japanese uses Noto Sans JP. Enable Outline and set its color and width per text. Width is in text-image pixels and accepts decimals. Check wrapping and fit in the UI Layout bounds after changing the font.",
			EditorComponentCategory::Rendering,
			SceneAndPrefabContext, 3, 39, "",
			EditorComponentTagBit(EditorComponentTag::TwoD) |
			EditorComponentTagBit(EditorComponentTag::UI)
		},
		{
			"TextMotion", "文字演出", "Text Motion",
			"TextRendererに対する再利用可能な2D文字演出clipを設定します。",
			"Configures reusable 2D text motion clips for a TextRenderer.",
			EditorComponentCategory::Animation,
			SceneAndPrefabContext, 37, 40, "TextRenderer",
			EditorComponentTagBit(EditorComponentTag::TwoD) |
			EditorComponentTagBit(EditorComponentTag::UI) |
			EditorComponentTagBit(EditorComponentTag::Animation) |
			EditorComponentTagBit(EditorComponentTag::Event)
		},
		{
			"Camera", "カメラ", "Camera",
			"Sceneを描画する視点と投影設定を保持します。",
			"Stores the viewpoint and projection settings used to render a scene.",
			EditorComponentCategory::Camera,
			SceneContext, 4, -1, "",
			EditorComponentTagBit(EditorComponentTag::ThreeD) |
			EditorComponentTagBit(EditorComponentTag::Camera)
		},
		{
			"Light", "ライト", "Light",
			"Directional、Point、Spot Lightを設定します。",
			"Configures a directional, point, or spot light.",
			EditorComponentCategory::World,
			SceneContext, 5, -1, "",
			EditorComponentTagBit(EditorComponentTag::ThreeD)
		},
		{
			"MonitorRenderer", "モニター表示", "Monitor Renderer",
			"別Cameraの映像をScene内の面へ表示します。",
			"Displays another camera view on a surface in the scene.",
			EditorComponentCategory::Rendering,
			SceneContext, 6, -1, "",
			EditorComponentTagBit(EditorComponentTag::ThreeD) |
			EditorComponentTagBit(EditorComponentTag::Camera)
		},
		{
			"CameraSwitcher", "カメラ切替", "Camera Switcher",
			"複数Cameraの手動切替設定を保持します。",
			"Stores manual switching settings for multiple cameras.",
			EditorComponentCategory::Camera,
			SceneContext, 7, -1, "",
			EditorComponentTagBit(EditorComponentTag::Camera)
		},
		{
			"ThirdPersonCamera", "三人称カメラ", "Third Person Camera",
			"対象を追従する三人称カメラを設定します。「戦闘注視の敵寄り」は攻撃開始時に選ばれた敵への表示上の注視量です。0（既定）はプレイヤー、0.5は中間、1は敵中心です。遮蔽建物の最低表示率は0〜100％（既定50％）です。0％では完全にフェードした棟とその輪郭が消え、100％では建物のフェードと連動する輪郭を無効にします。「透過判定を注視点の手前で止める距離」はワールド単位です。0（既定）は注視点まで判定し、値を増やすと手前で判定を打ち切ります。カメラと注視点の距離以上にすると建物は透過しません。「透過判定の横幅（片側）」はカメラから判定終点まで一定です。0（既定）は中心線、1は視線の左右に各1ワールド単位です。",
			"Configures a third-person camera that follows a target. Combat Focus toward Enemy shifts the view toward the enemy selected at attack start. Use 0 (default) for the player, 0.5 for the midpoint, or 1 for the enemy center. Minimum occluding building coverage ranges from 0 to 100% (default 50%). At 0%, fully faded buildings and their outlines disappear. At 100%, building fade and its associated outlines are disabled. Building Fade Distance before Focus uses world units. At 0 (default) the check reaches the focus. Increase it to stop earlier. A value at or beyond the camera-to-focus distance disables building fade for that view. Building Fade Width (Per Side) is constant from the camera to the check endpoint. Use 0 (default) for the center line or 1 for one world unit on each side of the line of sight.",
			EditorComponentCategory::Camera,
			SceneContext, 8, -1, "Camera",
			EditorComponentTagBit(EditorComponentTag::Camera) |
			EditorComponentTagBit(EditorComponentTag::Player)
		},
		{
			"EntityReference", "Entity参照", "Entity Reference",
			"別Entityへの名前とID参照を保持します。",
			"Stores a name and ID reference to another entity.",
			EditorComponentCategory::EventAndFlow,
			SceneContext, 9, -1, "",
			EditorComponentTagBit(EditorComponentTag::Reference) |
			EditorComponentTagBit(EditorComponentTag::Event)
		},
		{
			"SceneTransition", "Scene遷移", "Scene Transition",
			"移動先Sceneと遷移条件の設定を保持します。",
			"Stores destination scene and transition settings.",
			EditorComponentCategory::EventAndFlow,
			SceneContext, 10, -1, "",
			EditorComponentTagBit(EditorComponentTag::Event)
		},
		{
			"CameraPath", "カメラ経路", "Camera Path",
			"複数Pointを使ったCamera移動経路を定義します。",
			"Defines camera movement through multiple path points.",
			EditorComponentCategory::Camera,
			SceneContext, 11, -1, "",
			EditorComponentTagBit(EditorComponentTag::Camera) |
			EditorComponentTagBit(EditorComponentTag::Animation)
		},
		{
			"CameraPathPoint", "カメラ経路Point", "Camera Path Point",
			"CameraPath上の位置、時間、補間を設定します。",
			"Configures position, duration, and easing on a camera path.",
			EditorComponentCategory::Camera,
			SceneContext, 12, -1, "",
			EditorComponentTagBit(EditorComponentTag::Camera)
		},
		{
			"PhysicsBody", "物理Body", "Physics Body",
			"重力、速度、固定軸などの物理状態を設定します。",
			"Configures gravity, velocity, and constrained axes for physics.",
			EditorComponentCategory::Physics,
			SceneContext, 13, -1, "",
			EditorComponentTagBit(EditorComponentTag::Physics)
		},
		{
			"PlayerBehavior", "プレイヤー操作", "Player Behavior",
			"プレイヤーの移動と基本入力動作を設定します。",
			"Configures player movement and basic input behavior.",
			EditorComponentCategory::Gameplay,
			SceneContext, 14, -1, "",
			EditorComponentTagBit(EditorComponentTag::Player)
		},
		{
			"PickupWeapon", "拾得武器", "Pickup Weapon",
			"武器別の耐久、HUDアイコンと装備時の姿勢を設定します。",
			"Sets weapon durability, its HUD icon, and the equipped pose.",
			EditorComponentCategory::Gameplay, SceneAndPrefabContext, 54, 54, "",
			EditorComponentTagBit(EditorComponentTag::Combat) | EditorComponentTagBit(EditorComponentTag::Prefab)
		},
		{
			"WeaponPickup", "武器拾得", "Weapon Pickup",
			"初期武器、装備先、拾得条件、飛来時間、持ち替えスローを設定します。武器が壊れた時点からスローの実秒を数え、次の武器を呼び寄せられます。「入り時間（実秒）」は全体時間に含まれ、0なら即時適用です。スロー中の拾得距離は倍率で調整できます。",
			"Sets the initial weapon, mount, pickup conditions, flight time and break swap slow motion. When the weapon breaks, the real-time timer starts and pickup becomes available. Fade-in Time is included in the total duration. Set it to 0 to apply the effect immediately. A separate multiplier adjusts pickup distance during slow motion.",
			EditorComponentCategory::Gameplay, SceneAndPrefabContext, 55, 55, "PlayerBehavior",
			EditorComponentTagBit(EditorComponentTag::Player)
		},
		{
			"WeaponSwapPostEffect", "武器持替の画面効果", "Weapon Swap Post Effect",
			"武器が壊れた瞬間から、武器拾得の持ち替えスロー中だけ主画面の効果を上書きできます。効果ごとに通常値を継承するか選び、上書きの有効を外すとその効果を一時停止できます。キャラクター残像も設定できます。新しい武器の装備または期限で終了します。",
			"Overrides main-view effects during Weapon Pickup's break swap slow motion. Choose inheritance or an override per effect, and uncheck Enabled in an override to turn that effect off. Character afterimages are optional. Effects last from weapon break until you equip a new weapon or the timer expires.",
			EditorComponentCategory::Rendering, SceneAndPrefabContext, 57, 57, "WeaponPickup",
			EditorComponentTagBit(EditorComponentTag::Player)
		},
		{
			"WeaponHud", "武器HUD", "Weapon HUD",
			"装備の耐久と手ぶら時の拾得案内を既存UIに割り当てます。「選択中のエフェクト」には深度テストが有効で深度書き込みが無効なCPU素材を指定します。正の有限周期のループも使用できます。「素材を編集」でオーラの色・大きさ・動きを調整できます。",
			"Binds weapon durability and unarmed pickup prompts to existing UI. Selected Weapon Effect uses a CPU asset with depth testing on and depth writes off. Loops may use a positive finite period. Use Edit Effect to adjust the aura's color, size, and motion.",
			EditorComponentCategory::Rendering, SceneAndPrefabContext, 56, 56, "",
			EditorComponentTagBit(EditorComponentTag::UI)
		},
		{
			"PlayerMovementBounds", "プレイヤー移動範囲", "Player Movement Bounds",
			"移動用当たり判定をワールドXZの範囲内に収め、接近時に境界を表示します。",
			"Contains the movement collider within a world XZ area and reveals the boundary nearby.",
			EditorComponentCategory::Gameplay,
			SceneContext, 50, -1, "PlayerBehavior",
			EditorComponentTagBit(EditorComponentTag::Player) | EditorComponentTagBit(EditorComponentTag::Physics)
		},
		{
			"AgentBehavior", "Agent移動", "Agent Behavior",
			"Agentの移動方式、速度、群れ設定を保持します。",
			"Stores agent movement, speed, and crowd settings.",
			EditorComponentCategory::Gameplay,
			SceneContext, 15, -1, "",
			EditorComponentTagBit(EditorComponentTag::Enemy)
		},
		{
			"AgentAttractor", "Agent誘導点", "Agent Attractor",
			"Agentを引き寄せる位置と強さを設定します。",
			"Configures a position and strength that attracts agents.",
			EditorComponentCategory::Gameplay,
			SceneContext, 16, -1, "",
			EditorComponentTagBit(EditorComponentTag::Enemy)
		},
		{
			"WaterVolume", "水中領域", "Water Volume",
			"水面表示、水中効果、移動補正の領域を設定します。",
			"Configures a volume for water rendering, underwater effects, and movement.",
			EditorComponentCategory::World,
			SceneContext, 17, -1, "",
			EditorComponentTagBit(EditorComponentTag::ThreeD) |
			EditorComponentTagBit(EditorComponentTag::Physics)
		},
		{
			"Animator", "Animator", "Animator",
			"モデルの既定クリップと、物理移動に合わせた任意の通常移動を設定します。",
			"Sets the model's default clip and optional locomotion driven by physical movement.",
			EditorComponentCategory::Animation,
			SceneAndPrefabContext, 18, 1, "",
			EditorComponentTagBit(EditorComponentTag::Animation) |
			EditorComponentTagBit(EditorComponentTag::Prefab)
		},
		{
			"OBBCollider", "当たり判定", "Box Collider",
			"箱型の接触・Trigger判定。静的なモデルのInspectorまたは「Componentを追加」から「メッシュからColliderを作成」を開きます。"
			"Sceneで建物を選ぶと「衝突部品」から自身または直下の判定専用の子を開けます。子から「元の建物へ戻る」で一覧に戻ります。"
			"フォルダーを右クリックし、直下の建物を「適用」で選びます。変更できる判定は「変更から除外」が初期OFFです。残す判定は生成済みの子も含めてONにします。"
			"緑の支持面・青の壁・黄の既存判定・紫の開口を確認します。保留中は赤い範囲と理由を確認し、除外を見直すか部位を分けます。途中候補は適用できません。"
			"矢印の行は手作り元を無効化、または生成子を更新・削除します。適用後に保存します。「手動判定に切り替える」で自動更新から外せます。リンク配置はPrefab原本を開きます。",
			"Box collision or trigger. Open Generate Colliders from Mesh in a static model's Inspector or Add Components. "
			"Select a building in Scene and open Collision Parts for its own collider or a direct collision-only child. Use Back to Building on the child to return to the list. "
			"Right-click a folder and use Apply to select direct placements. Exclude from changes starts off for eligible colliders. Turn it on to keep a manual or generated collider unchanged. "
			"Review green supports, blue walls, yellow retained colliders and violet openings. For a hold, check the red area and reason, then review exclusions or split the model. Incomplete previews cannot be applied. "
			"Arrows mark manual colliders to disable or generated children to update or remove. Apply, then save. Use Keep as Manual Collider to detach a child. Open the source prefab for linked models.",
			EditorComponentCategory::Physics,
			SceneAndPrefabContext, 19, 2, "",
			EditorComponentTagBit(EditorComponentTag::Physics) |
			EditorComponentTagBit(EditorComponentTag::Collision) |
			EditorComponentTagBit(EditorComponentTag::Prefab)
		},
		{
			"DeathReplay", "死亡後のスロー", "Death Slow Motion",
			"死亡後のスロー、3視点リプレイ、最後の画面保持を設定します。完了はUI Eventでメニューへ接続できます。", "Configures death slow motion, three-view replay and final-frame hold. A UI completion event can open a menu.",
			EditorComponentCategory::Gameplay, SceneAndPrefabContext, 47, 47, "",
			EditorComponentTagBit(EditorComponentTag::Combat)
		},
		{
			"DeathResponse", "死亡時の対応", "Death Response",
			"Healthの死亡確定・停止範囲・演出開始を設定します。", "Configures death, participation stop and presentation start.",
			EditorComponentCategory::Gameplay, SceneAndPrefabContext, 46, 46, "",
			EditorComponentTagBit(EditorComponentTag::Combat)
		},
		{
			"StatTextDisplay", "能力値表示", "Stat Text Display",
			"StatSetの現在値を同じEntityの文字に表示します。", "Displays a StatSet value using this Entity's text.",
			EditorComponentCategory::Gameplay, SceneAndPrefabContext, 48, 48, "",
			EditorComponentTagBit(EditorComponentTag::UI)
		},
		{
			"RunUpgrade", "プレイ中の強化定義", "Run Upgrade Definitions",
			"Playerの強化候補を定義します。討伐数やPhase進行による三択から取得し、プレイ終了時に初期化します。飛来攻撃の効果量は、呼び寄せる武器の飛来時の最大倍率です。",
			"Defines Player upgrades drawn for kill milestones or phases and reset at run end. The Weapon Flight Attack value is the called weapon's maximum scale during flight.",
			EditorComponentCategory::Gameplay, SceneAndPrefabContext, 49, 49, "",
			EditorComponentTagBit(EditorComponentTag::Combat) | EditorComponentTagBit(EditorComponentTag::Player)
		},
		{
			"UpgradeSelection", "強化の三択画面", "Upgrade Selection",
			"対象Player、三つのカード、決定ボタンを接続します。任意の詳細表示スイッチを設定すると、三候補の説明をまとめて表示・非表示にできます。MenuPanelとGamePauseを併用します。",
			"Connects the Player, three cards, a confirm button and an optional switch to show or hide all three descriptions. Uses MenuPanel and GamePause.",
			EditorComponentCategory::Gameplay, SceneAndPrefabContext, 50, 50, "",
			EditorComponentTagBit(EditorComponentTag::UI)
		},
		{
			"Particle", "パーティクル", "Particle",
			"条件ごとに粒子やレイマーチを再生します。武器ルートでは技の区間とモデル上の位置を指定してCPU粒子を放出できます。武器トレイルの区間・基部・先端は攻撃タイムラインでも編集できます。",
			"Plays particles or raymarch volumes on selected triggers. Weapon-root rows can emit CPU particles from a model point during a specified attack interval. Edit a weapon trail's interval, base and tip in the attack timeline.",
			EditorComponentCategory::Rendering,
			SceneAndPrefabContext, 51, 51, "",
			EditorComponentTagBit(EditorComponentTag::ThreeD) | EditorComponentTagBit(EditorComponentTag::Combat)
		},
		{
			"Health", "被弾・無敵", "Health",
			"StatSetのHPへの被弾受付と、攻撃者共通の無敵時間を設定します。",
			"Configures HP damage acceptance and invulnerability shared across attackers.",
			EditorComponentCategory::Gameplay,
			SceneAndPrefabContext, 44, 44, "",
			EditorComponentTagBit(EditorComponentTag::Combat)
		},
		{
			"StatSet", "能力値", "Stat Set",
			"HPやPoiseなどの値と範囲を定義します。",
			"Defines values and ranges such as HP and poise.",
			EditorComponentCategory::Gameplay,
			SceneAndPrefabContext, 20, 45, "",
			EditorComponentTagBit(EditorComponentTag::Combat)
		},
		{
			"StateMachine", "状態管理", "State Machine",
			"状態とAction IDによる遷移を設定します。",
			"Configures states and transitions driven by action IDs.",
			EditorComponentCategory::Gameplay,
			SceneAndPrefabContext, 21, 9, "",
			EditorComponentTagBit(EditorComponentTag::Animation) |
			EditorComponentTagBit(EditorComponentTag::Event) |
			EditorComponentTagBit(EditorComponentTag::Prefab)
		},
		{
			"EventTrigger", "イベントTrigger", "Event Trigger",
			"開始、入力、状態条件からActionを要求します。",
			"Requests actions from start, input, or state conditions.",
			EditorComponentCategory::EventAndFlow,
			SceneAndPrefabContext, 22, 12, "",
			EditorComponentTagBit(EditorComponentTag::Event)
		},
		{
			"MenuPanel", "メニュー画面", "Menu Panel",
			"制作サイズ・選択肢・標準キー/マウス操作を設定します。マウスは項目の枠内で押して離すと決定。表示開始条件から死亡リプレイ完了にも接続できます。",
			"Configure reference size, items and keyboard/mouse controls. Mouse confirmation requires pressing and releasing inside an item's bounds. Open Conditions can connect death replay completion.",
			EditorComponentCategory::EventAndFlow,
			SceneAndPrefabContext, 38, 13, "",
			EditorComponentTagBit(EditorComponentTag::UI) | EditorComponentTagBit(EditorComponentTag::Event)
		},
		{
			"MenuItem", "メニュー項目", "Menu Item",
			"標準メニューでは配置・文字・画像背景・選択表示・決定処理を一か所で編集します。必要な補助Componentを同じEntityに用意します。",
			"Edit placement, text, image background, selection visuals and confirmation together, using helper components on the same entity.",
			EditorComponentCategory::EventAndFlow,
			SceneAndPrefabContext, 39, 14, "",
			EditorComponentTagBit(EditorComponentTag::UI) | EditorComponentTagBit(EditorComponentTag::Event)
		},
		{
			"GameCameraOptions", "カメラ設定画面", "Camera Options Panel",
			"設定メニューの6つの操作項目、任意のHP表示項目と状態表示を接続します。感度、反転、HP表示はゲーム内で利用者別に設定します。",
			"Connects the six camera settings items, an optional HP Display item, and status text. Set sensitivity, inversion and HP display per user in the game.",
			EditorComponentCategory::EventAndFlow,
			SceneAndPrefabContext, 58, 58, "MenuPanel",
			EditorComponentTagBit(EditorComponentTag::UI) | EditorComponentTagBit(EditorComponentTag::Event)
		},
		{
			"GamePause", "ゲーム内ポーズ", "Game Pause",
			"ゲーム内ポーズ画面とポーズ中のBGM方針を設定します。",
			"Configures the in-game pause panel and BGM pause policy.",
			EditorComponentCategory::EventAndFlow,
			SceneContext, 40, -1, "",
			EditorComponentTagBit(EditorComponentTag::UI) | EditorComponentTagBit(EditorComponentTag::Event)
		},
		{
			"AudioSource", "Audio Source", "Audio Source",
			"2Dまたは3D Audio ClipのBus、再生開始、Loopを設定します。『有効化時に再生』はPlay中に音源が有効になったとき一度再生し、無効化時は既存の停止設定に従います。『ドップラー強度』は非ストリーミングの3D点音源とモノラル変換点音源に適用し、0は基準音程、1は標準の効果です。軌道とカメラを含めた変化はEditor Playで確認します。",
			"Configures a 2D or 3D audio clip, bus, start playback, and loop. Play on Enable starts playback once when the source becomes active during Play and uses the existing stop setting on disable. Doppler Scale applies to non-streaming 3D point sources and point sources downmixed to mono. 0 keeps the base pitch and 1 uses the standard effect. Check the effect with the actual motion and camera in Editor Play.",
			EditorComponentCategory::World,
			SceneAndPrefabContext, 23, 10, "",
			EditorComponentTagBit(EditorComponentTag::TwoD) |
			EditorComponentTagBit(EditorComponentTag::ThreeD) |
			EditorComponentTagBit(EditorComponentTag::Event) |
			EditorComponentTagBit(EditorComponentTag::Prefab)
		},
		{
			"AudioListener", "Audio Listener", "Audio Listener",
			"3D Audioの聴取位置と向きを、CameraまたはEntityから決定します。",
			"Selects the Camera or Entity pose used to hear 3D audio.",
			EditorComponentCategory::World,
			SceneContext, 24, -1, "",
			EditorComponentTagBit(EditorComponentTag::ThreeD) |
			EditorComponentTagBit(EditorComponentTag::Camera)
		},
		{
			"PostProcessProfileManager", "PostEffect Profile管理", "Post Process Profile Manager",
			"複数のPostEffect設定と切替対象を保持します。",
			"Stores multiple post-process settings and selectable profiles.",
			EditorComponentCategory::Rendering,
			SceneContext, 23, -1, "",
			EditorComponentTagBit(EditorComponentTag::PostEffect)
		},
		{
			"PrefabAnimator", "Prefab Pose Animation", "Prefab Animator",
			"Prefab EntityのTransform Pose Clipを再生します。",
			"Plays transform pose clips for prefab entities.",
			EditorComponentCategory::Animation,
			SceneAndPrefabContext, 24, 6, "",
			EditorComponentTagBit(EditorComponentTag::Animation) |
			EditorComponentTagBit(EditorComponentTag::Prefab)
		},
		{
			"Faction", "陣営", "Faction",
			"戦闘判定に使用する所属Teamを設定します。",
			"Configures the team used by combat filtering.",
			EditorComponentCategory::Gameplay,
			SceneAndPrefabContext, 25, 8, "",
			EditorComponentTagBit(EditorComponentTag::Combat) |
			EditorComponentTagBit(EditorComponentTag::Prefab)
		},
		{
			"HitBox", "攻撃判定", "Hit Box",
			"攻撃のダメージ・水平／上向きの吹き飛ばしを設定します。「プレイヤーの操作硬直（秒）」は有効な命中で生存したPlayerの操作を止める時間です。0は追加の硬直なし。敵Prefabの体当たりが参照する子で調整します。",
			"Sets damage and horizontal/vertical knockback. Player input stun (seconds) stops controls on a surviving player after an accepted hit. Zero adds no input stun. Edit the child HitBox referenced by the enemy's charge.",
			EditorComponentCategory::Physics,
			SceneAndPrefabContext, 26, 3, "",
			EditorComponentTagBit(EditorComponentTag::Combat) |
			EditorComponentTagBit(EditorComponentTag::Collision) |
			EditorComponentTagBit(EditorComponentTag::Prefab)
		},
		{
			"HurtBox", "被攻撃判定", "Hurt Box",
			"攻撃を受ける領域とDamage倍率を設定します。",
			"Configures a hittable area and its damage multiplier.",
			EditorComponentCategory::Physics,
			SceneAndPrefabContext, 27, 4, "",
			EditorComponentTagBit(EditorComponentTag::Combat) |
			EditorComponentTagBit(EditorComponentTag::Collision) |
			EditorComponentTagBit(EditorComponentTag::Prefab)
		},
		{
			"HitReaction", "被弾Reaction", "Hit Reaction",
			"Poise、Knockback、被弾Stateの反応を設定します。",
			"Configures poise, knockback, and hit-state reactions.",
			EditorComponentCategory::Gameplay,
			SceneContext, 28, -1, "",
			EditorComponentTagBit(EditorComponentTag::Combat)
		},
		{
			"DeathPresentation", "死亡演出", "Death Presentation",
			"死亡State、非Active化までの時間、Effectを設定します。",
			"Configures death state, deactivation delay, and effects.",
			EditorComponentCategory::Gameplay,
			SceneContext, 29, -1, "",
			EditorComponentTagBit(EditorComponentTag::Combat) |
			EditorComponentTagBit(EditorComponentTag::Enemy)
		},
		{
			"BoneAttachment", "Bone追従", "Bone Attachment",
			"EntityをModelのBoneへ追従させます。",
			"Attaches an entity to a bone in a model.",
			EditorComponentCategory::Animation,
			SceneAndPrefabContext, 30, 5, "",
			EditorComponentTagBit(EditorComponentTag::Animation) |
			EditorComponentTagBit(EditorComponentTag::Prefab)
		},
		{
			"EnemyBehavior", "敵の基本行動", "Enemy Behavior",
			"対象・位置取り・移動速度・体当たりの構え／方向固定時間とばらつき・中断条件を設定します。「エディター→敵→小型敵から制作」から「複製して別名保存」で独立Prefabを作ります。「見た目・色」で身体の材質の上書きと色を有効にします。暗い模様の影響を外す場合は「白テクスチャを使う」を選びます。「命中・吹き飛ばし・硬直」は攻撃子を編集します。撃破報酬を「強化を必ずドロップ」にすると、奇襲・通常スポナー・直接配置でPlayerが倒したときに金平糖を1個出します。規定枠外の直接配置は総討伐数と通常進捗に加算しません。Prefabを保存し、ゲーム進行の「路地の奇襲地点」で割り当ててSceneを保存します。",
			"Sets targeting, positioning, movement, charge aim/locked timing, variation and interruption. In Editors > Enemy > Author from SimpleEnemy, save an independent copy. Open Appearance and color, enable the material override and color, and optionally use the white texture to remove dark albedo markings. Hit, knockback and stun opens the attack child. Guaranteed upgrade drop awards one pickup on a player kill for ambush, ordinary spawner or placed enemies. Direct placements outside the finite slots do not advance the kill total or normal progress. Save the prefab, assign it in Game Flow Director > Alley ambush sites, then save the scene.",
			EditorComponentCategory::Gameplay,
			SceneAndPrefabContext, 31, 31, "",
			EditorComponentTagBit(EditorComponentTag::Combat) |
			EditorComponentTagBit(EditorComponentTag::Enemy)
		},
		{
			"EnemySpawner", "敵の生成", "Enemy Spawner",
			"Prefabから敵を生成し、同時上限と再生成間隔を管理します。討伐方式の総討伐枠には初期出現分を含め、総討伐枠の0は未設定です。分散方式で登録する地点は総討伐枠を1〜6体かつ地点の同時上限以下にし、初期数0なら戦闘中、総討伐枠と同じ数なら開幕に出現します。「エディター→敵→通常スポナー」またはHierarchyの「＋」で所有元を選び、出現中心を追加します。印を選んで矢印をドラッグするかXYZを入力し「適用」後にSceneを保存します。中心は親に追従しないワールド座標、円は同じ高さの散布半径です。地点ごとに敵Prefab・数・間隔を設定できます。座標行が空なら従来の原点を使います。ウェーブはゲーム進行で割り当てた地点から指定数を出します。",
			"Spawns enemies from a prefab and controls the active limit and interval. Total Kill Slots includes opening enemies in kill milestones, and zero slots means unconfigured. In Distributed Offscreen, assign 1–6 slots per spawner within its Max Alive. An Initial Count of zero schedules the group during combat, and a full count places it at the opening. Open Editors > Enemy > Normal spawners or Hierarchy > +, select the owner and add a center. Select a marker and drag its arrow or enter XYZ. Apply and save the scene. Centers stay in world space when the parent moves. The circle shows the horizontal spawn radius. Each row has its own prefab, counts and timing. An empty list uses the legacy origin. Assign a wave's point and count in Game Flow.",
			EditorComponentCategory::Gameplay,
			SceneContext, 32, -1, "",
			EditorComponentTagBit(EditorComponentTag::Enemy) |
			EditorComponentTagBit(EditorComponentTag::Spawn)
		},
		{
			"MilestoneUpgradePickup", "金平糖拾得", "Milestone Upgrade Pickup",
			"ドロップPrefabのルートに一つ追加します。拾得半径の既定は2.5ワールド単位で、プレイヤーと金平糖の足元から測ります。出現音と拾得音は任意です。三粒の寸法と色はMeshRendererと材質、浮かせる高さは表示子のTransformとPrefabAnimatorで調整します。ルートのPrefabAnimatorには一回再生のSpawnとCollect、ループのIdleを用意します。拾得操作はPlayerのEventTriggerで設定します。",
			"Add one to the drop prefab root. Pickup Radius defaults to 2.5 world units, measured between the player's feet and the pickup's floor anchor. Spawn and collect sounds are optional. Edit the pieces' size and color with MeshRenderer and materials, and their hover height with visual-child transforms and PrefabAnimator. On the root animator, use one-shot Spawn and Collect clips and a looping Idle. Bind input on the Player EventTrigger.",
			EditorComponentCategory::Gameplay, PrefabContext, -1, 59, "",
			EditorComponentTagBit(EditorComponentTag::Prefab) | EditorComponentTagBit(EditorComponentTag::Spawn)
		},
		{
			"Projectile", "飛翔体", "Projectile",
			"飛翔方向、速度、寿命、命中時Damageを設定します。",
			"Configures projectile direction, speed, lifetime, and hit damage.",
			EditorComponentCategory::Physics,
			SceneContext, 33, -1, "",
			EditorComponentTagBit(EditorComponentTag::Combat) |
			EditorComponentTagBit(EditorComponentTag::Physics)
		},
		{
			"AttackSet", "攻撃Set", "Attack Set",
			"攻撃定義、判定区間、演出、任意の武器専用派生を設定します。プレイヤーエディターの「移動と時間」で剣の空中派生を編集し、技別の「画面揺れ」で発生時刻・強さ・長さを調整します。攻撃タイムラインで振り音、任意の命中音、耐久を使い切ったときの破壊方式を設定します。「タイムラインで指定」を選ぶと攻撃開始からの秒を指定でき、停止位置も使えます。新規技は「最後の判定が終わったら」、既存技で設定がない場合は「命中した瞬間」です。",
			"Sets attacks, hit windows, effects and optional weapon-specific branches. Edit the sword's air branch under Movement and Timing, and use each attack's Screen Shake to set its time, strength and duration. Use the attack timeline for swing and optional hit sounds and to choose when the weapon breaks after depleting durability. Set in Timeline accepts seconds from attack start or the paused playhead. New attacks default to After Last Hit Window. Existing attacks without a setting use On Hit.",
			EditorComponentCategory::Animation,
			PrefabContext, -1, 7, "",
			EditorComponentTagBit(EditorComponentTag::Combat) |
			EditorComponentTagBit(EditorComponentTag::Animation) |
			EditorComponentTagBit(EditorComponentTag::Prefab)
		}
	}};

	int GetContextOrder(
		const EditorComponentDefinition& definition,
		EditorComponentContext context
	) {
		return context == EditorComponentContext::Scene
			? definition.sceneOrder
			: definition.prefabOrder;
	}

	std::vector<const EditorComponentDefinition*> BuildContextDefinitions(
		EditorComponentContext context
	) {
		std::vector<const EditorComponentDefinition*> result;
		for (const EditorComponentDefinition& definition : kDefinitions) {
			if (SupportsEditorComponentContext(definition, context)) {
				result.push_back(&definition);
			}
		}
		std::sort(
			result.begin(),
			result.end(),
			[context](
				const EditorComponentDefinition* left,
				const EditorComponentDefinition* right
			) {
				return GetContextOrder(*left, context) <
					GetContextOrder(*right, context);
			}
		);
		return result;
	}
}

const std::vector<const EditorComponentDefinition*>&
GetEditorComponentDefinitions(EditorComponentContext context) {
	static const std::vector<const EditorComponentDefinition*> sceneDefinitions =
		BuildContextDefinitions(EditorComponentContext::Scene);
	static const std::vector<const EditorComponentDefinition*> prefabDefinitions =
		BuildContextDefinitions(EditorComponentContext::Prefab);
	return context == EditorComponentContext::Scene
		? sceneDefinitions
		: prefabDefinitions;
}

const EditorComponentDefinition* FindEditorComponentDefinition(
	std::string_view type
) {
	const auto found = std::find_if(
		kDefinitions.begin(),
		kDefinitions.end(),
		[type](const EditorComponentDefinition& definition) {
			return type == definition.type;
		}
	);
	return found == kDefinitions.end() ? nullptr : &*found;
}

bool SupportsEditorComponentContext(
	const EditorComponentDefinition& definition,
	EditorComponentContext context
) {
	return (
		definition.contextMask & static_cast<uint8_t>(context)
	) != 0;
}

const char* GetEditorComponentDisplayName(
	const EditorComponentDefinition& definition,
	EditorLanguage language
) {
	return SelectEditorText(
		language,
		definition.japaneseName,
		definition.englishName
	);
}

const char* GetEditorComponentDescription(
	const EditorComponentDefinition& definition,
	EditorLanguage language
) {
	return SelectEditorText(
		language,
		definition.japaneseDescription,
		definition.englishDescription
	);
}

const char* GetEditorComponentCategoryDisplayName(
	EditorComponentCategory category,
	EditorLanguage language
) {
	switch (category) {
	case EditorComponentCategory::Rendering:
		return SelectEditorText(language, "描画", "Rendering");
	case EditorComponentCategory::World:
		return SelectEditorText(language, "環境", "World");
	case EditorComponentCategory::Camera:
		return SelectEditorText(language, "カメラ", "Camera");
	case EditorComponentCategory::Physics:
		return SelectEditorText(language, "物理・判定", "Physics");
	case EditorComponentCategory::Gameplay:
		return SelectEditorText(language, "ゲーム動作", "Gameplay");
	case EditorComponentCategory::Animation:
		return SelectEditorText(language, "Animation", "Animation");
	case EditorComponentCategory::EventAndFlow:
		return SelectEditorText(language, "イベント・遷移", "Events and Flow");
	}
	return "";
}

const std::vector<EditorComponentTag>& GetEditorComponentTags() {
	static const std::vector<EditorComponentTag> tags(
		kTags.begin(),
		kTags.end()
	);
	return tags;
}

bool HasEditorComponentTag(
	const EditorComponentDefinition& definition,
	EditorComponentTag tag
) {
	return (definition.tagMask & EditorComponentTagBit(tag)) != 0;
}

const char* GetEditorComponentTagId(EditorComponentTag tag) {
	switch (tag) {
	case EditorComponentTag::TwoD: return "2D";
	case EditorComponentTag::ThreeD: return "3D";
	case EditorComponentTag::UI: return "UI";
	case EditorComponentTag::Camera: return "Camera";
	case EditorComponentTag::Physics: return "Physics";
	case EditorComponentTag::Collision: return "Collision";
	case EditorComponentTag::Combat: return "Combat";
	case EditorComponentTag::Player: return "Player";
	case EditorComponentTag::Enemy: return "Enemy";
	case EditorComponentTag::Animation: return "Animation";
	case EditorComponentTag::Event: return "Event";
	case EditorComponentTag::Spawn: return "Spawn";
	case EditorComponentTag::Reference: return "Reference";
	case EditorComponentTag::PostEffect: return "PostEffect";
	case EditorComponentTag::Prefab: return "Prefab";
	}
	return "";
}

const char* GetEditorComponentTagDisplayName(
	EditorComponentTag tag,
	EditorLanguage language
) {
	switch (tag) {
	case EditorComponentTag::TwoD:
		return "2D";
	case EditorComponentTag::ThreeD:
		return "3D";
	case EditorComponentTag::UI:
		return "UI";
	case EditorComponentTag::Camera:
		return SelectEditorText(language, "カメラ", "Camera");
	case EditorComponentTag::Physics:
		return SelectEditorText(language, "物理", "Physics");
	case EditorComponentTag::Collision:
		return SelectEditorText(language, "判定", "Collision");
	case EditorComponentTag::Combat:
		return SelectEditorText(language, "戦闘", "Combat");
	case EditorComponentTag::Player:
		return SelectEditorText(language, "プレイヤー", "Player");
	case EditorComponentTag::Enemy:
		return SelectEditorText(language, "敵", "Enemy");
	case EditorComponentTag::Animation:
		return SelectEditorText(language, "Animation", "Animation");
	case EditorComponentTag::Event:
		return SelectEditorText(language, "イベント", "Event");
	case EditorComponentTag::Spawn:
		return SelectEditorText(language, "生成", "Spawn");
	case EditorComponentTag::Reference:
		return SelectEditorText(language, "参照", "Reference");
	case EditorComponentTag::PostEffect:
		return SelectEditorText(language, "PostEffect", "PostEffect");
	case EditorComponentTag::Prefab:
		return SelectEditorText(language, "Prefab", "Prefab");
	}
	return "";
}
