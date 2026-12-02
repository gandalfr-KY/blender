# VRChat ワールド制作向け Blender 最適化設計書

Blender 5.2.5 LTS（`5f2fd03c`）の静的調査と 6.2 Astra のアーキテクチャ監査に基づく。行番号は調査時点の実装を指す。進捗と運用は [ロードマップ](ROADMAP.md)、計測手順と採用判定は [ベンチマーク README](README.md) を参照。

各候補は個別フラグで切り替え、同一バイナリで A/B 比較する。候補の区分は Cat 1 がアルゴリズム・処理量、Cat 2 がデータ構造、Cat 3 が実行効率。採否は主要指標の 5% 以上の改善、出力・状態の等価性、メモリ回帰の有無で判定する。GPU ケースでは PID 別 VRAM と WDDM Shared Usage のピーク・定常値も照合する。

## 0. Phase 1・2 共通基盤

### 実行時 GPU メモリ予算 (`gpu_memory_budget`)

- `source/blender/gpu/vulkan/vk_backend.cc:498` の LUID コピーを修正する。`deviceLUIDValid` の場合に `deviceLUID` の 8 バイトをコピーし、`deviceNodeMask` の単一セットビットの位置を 0 始まりの DXGI ノードインデックスに変換する。無効な LUID やノードマスクは照会失敗として扱う。
- `intern/ghost/intern/GHOST_ContextVK.cc:305` で `VK_EXT_memory_budget` を利用可能な場合に有効化し、有効化できた場合に限って対応する VMA フラグを設定する。Vulkan のヒープ、DXGI のセグメントごとに `max(0, budget - usage)` を公開する。減算前に大小を判定してアンダーフローを防ぐ。
- Windows では対応アダプターとノードの `IDXGIAdapter3::QueryVideoMemoryInfo` で local・non-local の両セグメントを照会する。OpenGL では利用可能な NVX/ATI 拡張へフォールバックする。照会値には取得元を持たせ、GPU 余裕を取得できない場合は不明とし、プールや常駐キャッシュの拡大を抑える。OS の RAM 圧力は独立の指標として扱う。
- `gpu_texture.cc:247` の `GPU_texture_memory_usage_get()` のゼロ固定実装を、確保・解放に追従する 64 ビットのテクスチャ使用量集計に置き換える。内部集計とドライバーの予算・使用量は区別して扱う。

### Vulkan ステージングの会計と回収

Phase 1 の `BLENDER_VRCHAT_OPT_VK_READBACK_STAGING` と Phase 2 の `BLENDER_VRCHAT_OPT_VK_UPLOAD_STAGING` で、バイト数の会計とタイムラインに基づく回収を共用する。確保クラスは、順次書き込み用のアップロードと CPU キャッシュ付きの読み戻しに分ける。

- アップロードは GPU がアクセスする前にホスト書き込みをフラッシュし、GPU が消費した後に再利用する。
- 読み戻しはコピーを含む実際の GPU submit の完了を待ち、マップ範囲を invalidate してから CPU で読む。CPU の変換・コピーが終わるまでリースを保持する。
- 非コヒーレントなサブアロケーションを `nonCoherentAtomSize` 境界で分離し、フラッシュや invalidate が隣接リースに及ばないようにする。

## 1. 複数視点レンダリングと撮影（最大 5 バッチ）

### Batch 1 — オフスクリーンと描画リソース

- `BLENDER_VRCHAT_OPT_OFFSCREEN_POOL`（Cat 3、`gpu_py_offscreen.cc:315,476`、`gpu_viewport.cc:134,223,575`、`gpu_py_texture.cc:989`）。非 XR の同寸法 bind で color・overlay の再生成を省き、初回クリアを維持する。借用 depth は毎回 bind で張り直し、unbind で切り離す。`offscreen_look_per_capture` 向けに GPU コンテキスト単位のアイドルリースプールを設け、排他的に貸し出す。Python が `texture_color` の参照を保持している間は再貸出しせず、ドローエンジンの状態と時間方向の履歴はビューポートの所有者に閉じる。プール上限は GPU 予算に追従させる。
- `BLENDER_VRCHAT_OPT_DRAW_RESOURCE_REUSE`（Cat 1・3、`draw_manager.cc:36,114,190`、`draw_resource_finalize_comp.glsl:24`）。swap 後の物理バッファセットに対応する順序付きの行列・境界・情報入力が一致し、そのスロットの finalize 済み出力が有効なときだけ、転送と finalize dispatch を省く。finalize は `ObjectInfos` をその場で書き換えるため、ミス時は生入力を復元してから再実行する。`scene.camera` の変更でも増える depsgraph カウンターは補助情報に留める。

### Batch 2 — EEVEE とレンダーパイプライン

- `BLENDER_VRCHAT_OPT_EEVEE_OPTIONAL_VECTOR`（Cat 1、`eevee_renderbuffers.cc:55`、`eevee_film.bsl.hh:836`、`eevee_view.cc:98,378`）。film reprojection、モーションブラーと DoF の後処理、速度を読むデータパスが無効であるか、読み出しが `vector_id != -1` によって抑止される場合に 1×1 のダミー `vector_tx` を使う。平面・キューブマッププローブのプリパスも対象にし、速度参照の有無を確認する。
- `BLENDER_VRCHAT_OPT_PIPELINE_DEPSGRAPH_REUSE`（Cat 1、`pipeline.cc:1878–1923`、`deg_builder_nodes_scene.cc:17`、`depsgraph_build.cc:340`）。明示的に所有されるレンダーバッチ内で、同一の生存中の `Main`、元シーン、レンダー用ビューレイヤーに限り `pipeline_depsgraph` を保持する。ショットごとに旧コンポジターを解放し、`DEG_graph_build_for_render_pipeline` で評価済み ID を再利用してグラフを再構築する。カメラ・フレーム・音声を評価した後に評価済みポインターを取り直す。所有者の差し替え、Undo、ファイル読み込みで無効化する。

### Batch 3 — 読み戻しと PNG 保存

- `BLENDER_VRCHAT_OPT_VK_READBACK_STAGING`（Cat 3、`vk_texture.cc:268,310`）。CPU キャッシュ付き読み戻しクラスを使い、GPU 完了と CPU 消費完了の両方をリースの再利用条件とする。
- `BLENDER_VRCHAT_OPT_PNG_BYTE_OUTPUT`（Cat 1・3、`colormanagement.cc:1565,2389`、`image_save.cc:1200`）。RGBA8 PNG 保存時の表示変換からバイト出力を直接得て、不要な float 出力と複製を省く。色・アルファ・ディザリングと保存結果の等価性を確認する。

### Batch 4 — 条件付き

Phase 0・1 のプロファイルで対象の主要指標に 5% 以上の改善余地がある候補を実施する。

- `BLENDER_VRCHAT_OPT_CYCLES_CAMERA_ONLY_SYNC`（`sync.cpp:108,297`）。カメラだけの変更と確認できる経路に同期を絞り、シーン側の変更があれば通常同期へ戻す。
- `BLENDER_VRCHAT_OPT_CYCLES_DENOISE_COMPACT_TRANSFER`（`denoiser_gpu.cpp:44,108,166`）。デノイザーが読む領域とチャンネルに転送を絞る。
- `BLENDER_VRCHAT_OPT_RENDER_CACHE_HEADROOM`（`pipeline.cc:603,1951`）。キャッシュ保持量を GPU 予算に連動させ、再生成コストとピーク・定常メモリを比較する。

## 2. 動的 VRAM、テクスチャ、シェーダーと GPU バックエンド（最大 3 バッチ）

### Batch 2A — 共通マテリアル準備

- `BLENDER_VRCHAT_OPT_SHADER_GRAPH_REUSE`（Cat 1、`gpu_material.cc:145`、`eevee_shader.cc:1508`）。同一の評価済みマテリアルツリーとリビジョンに属するパス間で、準備・インライン化済みの不変グラフを共有する。パス固有の加工は個別に行う。
- `BLENDER_VRCHAT_OPT_TEXTURE_PRELOAD_DEDUP`（Cat 1、`eevee_material.cc:139`）。同期単位で、CPU キャッシュと GPU スロットの両方が一致する静止画像プリロード要求をまとめる。

### Batch 2B — 共通の画像常駐管理とアップロード

- `BLENDER_VRCHAT_OPT_CLEAN_IMBUF_RELEASE`（Cat 3、`image.cc:4471,4998`、`cache.cc:172,193`）。OS の RAM 圧力下で、未編集・再生成可能な静止画像のキャッシュエントリーを対象とする。キャッシュのロック下で借用者・書き込み中の利用者がともにゼロと確認して退避する。`BKE_image_free_buffers` を経由しない CPU 専用の再取得経路で GPU テクスチャを保持し、元ファイルの外部変更を検出した場合は CPU・GPU の両表現を無効化する。
- `BLENDER_VRCHAT_OPT_IMAGE_VRAM_LRU`（Cat 2、`image_gpu.cc:648`、`view3d_draw.cc:1664`、`draw_pass.hh:1173`、`draw_command.cc:89`）。64 ビット会計と GPU 余裕に応じてテクスチャを LRU で退避する。遅延実行される `Texture **` の参照を保護するため、パスの最後の実行まで所有者・バリアント・タイル対応表を固定するか、全パスの参照が解消済みの境界でだけ退避する。
- `BLENDER_VRCHAT_OPT_IMAGE_UPLOAD_DIRECT`（Cat 1、`util_gpu.cc:132`、`image_gpu.cc:820`、`colormanagement.cc:2077`）。色・形式変換もアルファの premultiply も不要な経路で、転送側が消費するまで元画像の行を借用し、中間コピーを省く。

### Batch 2C — バックエンド固有の転送

Phase 0 で優位だったバックエンドを先に実装し、もう一方でも回帰を検証する。

- `BLENDER_VRCHAT_OPT_VK_UPLOAD_STAGING`（Cat 3、`vk_texture.cc:426,470`、`vk_vertex_buffer.cc:72`）。テクスチャと頂点バッファの転送に共通の順次書き込み用クラスを使う。
- `BLENDER_VRCHAT_OPT_GL_UPLOAD_ROW_LENGTH`（Cat 1、`gl_texture.cc:207`）。行ストライドを表現できる部分アップロードに `GL_UNPACK_ROW_LENGTH` を使い、転送後に pixel-store 状態を復元する。

## 3. MCP の反復編集とコアエンジン（最大 3 バッチ）

### Batch 3A — 大規模シーンの MCP 操作

- `BLENDER_VRCHAT_OPT_DEG_SPARSE`（Cat 1、`deg_eval_flush.cc:83,114`、`deg_eval.cc:176,324,475`）。触れたスケジューリング状態だけをクリアするところから始める。dirty の伝播範囲にはコンポーネント全体への flush と可視性の持ち越しを含める。等価性が確認できるまで、グラフ再構築と可視性遷移には既存の全走査を使う。
- `BLENDER_VRCHAT_OPT_COLLECTION_MEMBERSHIP`（Cat 2、`collection.cc:983,1111,1181,1686`）。オブジェクトから所属コレクションを引く逆引き索引を持つ。既存の走査順、編集可否・リンク済みデータのフィルター、ID リマップと Undo 時の整合性を保つ。
- `BLENDER_VRCHAT_OPT_RNA_NAME_INDEX`（Cat 2、`rna_main.cc:599`、`rna_access.cc:5226`）。`bpy.data.*` の名前検索に `Main`・コレクション単位のハッシュ索引を設ける。ライブラリをまたぐ同名 ID の最初の一致、ライブラリ指定検索、`r_index` の契約を保つ。追加・削除・改名・並べ替え・ライブラリ変更・リマップを含む検索結果に影響する変更で無効化する。

### Batch 3B — Undo

- `BLENDER_VRCHAT_OPT_EDITMESH_UNDO_REUSE`（Cat 1、`editmesh_undo.cc:977,992`）。トポロジーが安定し、変更範囲を監査済みの選択・座標編集に限り、不変の `CustomData` レイヤースナップショットを再利用する。
- `BLENDER_VRCHAT_OPT_MEMFILE_IMPLICIT_SHARING`（Cat 2、`writefile.cc:2269`、`undofile.cc:139`）。撤回した `MEMFILE_ID_REUSE` の後継。シリアライズ結果を正とし、CoW の所有権が強制されるペイロードに限り `ImplicitSharing` を拡張する。チャンク候補の探索を高速化する場合も、共有の確定前に `memcmp` でバイト一致を検証する。

### Batch 3C — 局所メッシュ編集と選択（条件付き）

Phase 0・3 のプロファイルに基づいて着手する。

- `BLENDER_VRCHAT_OPT_EDITMESH_VBO_RANGES`（`extract_mesh_vbo_pos.cc:69`、`editmesh_utils.cc:1799`）。頂点バッファ上の対応が安定している編集で、変更範囲だけを転送する。
- `BLENDER_VRCHAT_OPT_SELECT_GPU_BITMAP`（`draw_select_buffer.cc:89,141`）。GPU 側で選択 ID をビットマップに集約して読み戻し量を減らす。ID の集合と可視性判定を照合する。

## 4. ワールド仕上げ（UV・ベイク・I/O）と横断最適化（最大 3 バッチ）

### Batch 4A — UV

- `BLENDER_VRCHAT_OPT_UV_OVERLAP_INDEX`（Cat 1、`uv_pack.cc:2153,2212`）。`merge_overlap` に動的 AABB 空間索引を導入する。マージごとに索引を更新し、降順のマージ順序と厳密な三角形判定を維持する。
- `BLENDER_VRCHAT_OPT_UV_CHART_PARALLEL`（Cat 3、`uv_parametrizer.cc:638,4120,4136`、`linear_solver.cc:86,278`）。**監査判定は GO**。チャート内で完結する LSCM・ABF を `threading::parallel_for` で実行し、各チャートを 1 ワーカーだけが処理する。入力 UV は join まで固定し、`orig_uv` への書き込み、stretch 用乱数、状態遷移は直列で行う。TBB の並列度と行列分解のメモリ使用量を見て外側の同時実行数を制限する。
- `BLENDER_VRCHAT_OPT_UV_AABB_CONTIGUOUS`（Cat 2、`uv_pack.cc:427,1828,2074`）。`UVAABBIsland` を連続配置し、同順位での安定した順序を維持する。

### Batch 4B — ベイクと交換形式 I/O

- `BLENDER_VRCHAT_OPT_BAKE_IMAGE_INDEX`（Cat 1、`bake.cc:755`）。ベイク先画像を索引化して反復探索を減らし、出力画像の割り当てと順序を保つ。
- `BLENDER_VRCHAT_OPT_GLTF_MATERIAL_BUCKETS`（Cat 1、`primitive_extract.py:389`）。面をマテリアル単位に一度で振り分け、プリミティブと面の順序を保つ。
- `BLENDER_VRCHAT_OPT_BLEND_ZSTD_REUSE`（Cat 3、`writefile.cc:273,342,381`）。圧縮作業領域を再利用し、論理ストリームごとの初期化とエラー時の解放を維持する。保存後の再読み込みで同等性を確認する。
- `BLENDER_VRCHAT_OPT_FBX_MESH_RANGES`（Cat 3、`fbx_import_mesh.cc:53,431`）。連続範囲ごとに FBX メッシュを処理し、頂点・ループ・面と属性の対応を保つ。

### Batch 4C — 横断最適化（条件付き）

- `BLENDER_VRCHAT_OPT_ALLOC_MIMALLOC`（`mallocn_lockfree_impl.cc:165,306,396`）。割り当てプロファイルが改善余地を示した場合に、既存の lock-free `MEM_*` ヘッダーより下の確保・解放に限定して評価する。
- **SIMD の抽象化**。FBX 座標変換やベイクマスク充填などの密なループで、プロファイルが主要指標の 5% 以上の改善を裏づける場合に着手する。Google Highway と薄い内部ラッパーを 6.2 Astra と比較して選ぶ。生の intrinsics の直書きは禁止する。

## 5. 撤回・保留

### 撤回

- `MEMFILE_ID_REUSE` による ID 全体のシリアライズ省略。変更タグを伴わない Python・内部処理の変更を取りこぼし、Undo を検知できないまま破損させうる。
- コンパイル済みマテリアルの二重キャッシュ。`gpu_pass.cc` がすでにハッシュでパスを全体共有している。
- EEVEE バッファの重複縮小。`raycast_depth_tx`、`object_id_tx`、`prepass_normal_tx`、Cryptomatte は 5.2.5 で縮小済み。
- Cycles の汎用 BVH キャッシュ・無条件 refit。ジオメトリ、インスタンス、トポロジーの変更から再利用の安全性を一律に判断できない。
- UI・Outliner の一律抑止。バックグラウンドでは既存のハッシュとスキップ処理が適用される。
- high-to-low ベイクの raycast、BMesh 変換、FBX 圧縮の汎用並列化。対象経路には既存の並列処理または NumPy の一括処理がある。

### Phase 0 以降のプロファイルまで保留

- Depsgraph の SoA 化は `DEG_SPARSE` 後のプロファイルで再評価する。
- Python の非同期読み戻しと glTF バッファコピー削減は、同期待ちやコピーが主要なボトルネックとして残る場合に再評価する。
- `mimalloc` への切り替えと SIMD の抽象化は Batch 4C の条件に従う。
- `RENDER_CACHE_HEADROOM` は Phase 1 Batch 4 の条件に従う。

## 6. 論文ベースのアルゴリズム刷新候補（プロファイル駆動・追加設計カタログ）

### 6.1 レンダリング・アルゴリズム（Phase 1〜2 のプロファイル駆動追加候補）

- **`BLENDER_VRCHAT_OPT_EEVEE_LIGHT_DEPTH_SORT`** (Cat 1 · *Satish, Harris & Garland 2009* · `eevee_light_culling.bsl.hh:135,381`): GPU 上の可視ローカルライト深度ランクソート `O(L²)` を、小リスト高速パス＋大リスト固定パス Radix Sort `O(pL)` へ刷新（`(depth, compacted_index)` 同値順を完全維持）。
- **`BLENDER_VRCHAT_OPT_EEVEE_SHADOW_CASTER_BROADPHASE`** (Cat 1 · *Assarsson & Möller* · `eevee_shadow.cc:746,930`): 局所編集時の `変更バウンド × 全タイルマップ` 総当たり無効化を、ローカルライトのタイルマップ空間索引 `O(D log T + K)` に削減（旧・新バウンド両方クエリ、1タイル膨張とディレクショナル既存パス維持）。
- **`BLENDER_VRCHAT_OPT_EEVEE_PLANAR_PROBE_FRUSTUM`** (Cat 1 · *Assarsson & Möller* · `eevee_lightprobe_planar.cc:107`): EEVEE Planar Reflection Probe の未実装カリング TODO に対し、影響ボックスの保守的視錐台テストで不要な反射シーン描画をスキップ（プローブ順・レイヤー対応・ジッタ余裕を維持）。
- **`BLENDER_VRCHAT_OPT_CYCLES_LIGHT_TREE_INCREMENTAL`** (Cat 2 · *Conty & Kulla HPG 2018; Moreau, Pharr & Clarberg HPG 2019* · `light_tree.cpp:334,368`, `light.cpp:1453`): 単一ライト／剛体エミッシブ移動時に、不変エミッシブメッシュのローカルサブツリーを再利用してトップレベルのみ再構築（サンプリングと MIS PDF の完全一致を維持）。
- **条件付き（プロファイル顕在化時のみ）**：`BLENDER_VRCHAT_OPT_EEVEE_SHADOW_WORLD_PAGES`（A→B→A 視点ジャンプのワールド整列サンページキャッシュ）、`BLENDER_VRCHAT_OPT_CYCLES_BVH2_ROOT_BINNING`（*Wald 2007* · `binning.cpp:78`、CUDA/CPU ソフトウェア BVH2 の上位ビニング並列化）。

### 6.2 UV ソルバ・UV パック・VRChat 頻出メッシュ演算（Phase 4 強化候補）

- **`BLENDER_VRCHAT_OPT_UV_LSCM_CHOLESKY`** (Cat 1 · *Lévy et al. SIGGRAPH 2002; Amestoy et al. AMD* · `uv_parametrizer.cc:3156,3280`, `linear_solver.cc:278`): LSCM の対称正規方程式 $A_f^T A_f$ を `SparseLU` から AMD 順付き Sparse Cholesky（`SimplicialLDLT`）へ刷新（正ピボット・残差チェック付き、縮退チャートは LU フォールバック）。
- **`BLENDER_VRCHAT_OPT_UV_SLIM_SYMBOLIC_REUSE`** (Cat 1 · *Rabinovich et al. TOG 2017; Chen et al. CHOLMOD* · `slim.cpp:549,763`): Minimum Stretch (SLIM) で毎反復やり直している `SimplicialLDLT` の記号分解・疎構造構築をチャート単位で 1 回にキャッシュし、反復中は数値再分解のみ実行。
- **`BLENDER_VRCHAT_OPT_UV_ABF_SYMBOLIC_REUSE`** (Cat 1 · *Sheffer et al. TOG 2005* · `uv_parametrizer.cc:2567,2682`): ABF++ ニュートン反復の固定スパースパターン＋記号分解再利用（条件付きで符号反転後のガード付き Cholesky 検証）。
- **`BLENDER_VRCHAT_OPT_UV_PACK_OCCUPANCY_PYRAMID`** (Cat 2 · *Greene et al. 1993* · `uv_pack.cc:1338,1674`): xatlas 式ラスタ衝突探索にブロック最小距離ピラミッドを導入し、既存の逆順走査順を保ったまま空き領域を丸ごとスキップ（配置・密度完全維持）。
- **`BLENDER_VRCHAT_OPT_MIKKTSPACE_EDGE_PAIRING`** (Cat 1 & 3 · *Blelloch 1990* · `mikktspace.hh:351,609,745`, `mesh_tangent.cc:77`): FBX/glTF 書き出し等で呼ばれるタンジェント生成のシャード充填を prefix-sum 並列化し、ハッシュラン内の `O(k²)` エッジペアリングを無向溶接エッジキーによる線形ペアリングへ刷新。
- **`BLENDER_VRCHAT_OPT_DECIMATE_QEM_REUSE`** (Cat 1 & 3 · *Garland & Heckbert 1997* · `bmesh_decimate_collapse.cc:75,702,1230`): QEM Decimate の初期エッジコスト並列計算＋端点世代キーによる QEM 最小化キャッシュ再利用（既存のヒープ順序・崩壊順・UV 補間を完全維持）。
- **条件付き**：`BLENDER_VRCHAT_OPT_BOOLEAN_EXACT_PLANE_FILTER`（*Shewchuk; Zhou et al. 2016* · `mesh_intersect.cc:1319,2896`、GMP 平面生成前の認定浮動小数点棄却フィルタ）、`BLENDER_VRCHAT_OPT_BOOLEAN_MANIFOLD_FACE_MERGE`（`mesh_boolean_manifold.cc:1034,1457`、カット多発 n-gon の `O(ab)→O(a+b)`）。

### 6.3 横断的空間構造・メッシュ法線・ベイクマージン（Phase 3〜4 横断レバレッジ）

- **`BLENDER_VRCHAT_OPT_BAKE_MARGIN_FRONTIER`** (Cat 1 · *Lee 1961* · `bake.cc:143`, `filter.cc:203`): マスク付き Extend ベイクマージンの全画素反復 `O(Pm)` をマルチソース 4 近傍フロンティア＋層確定 8 近傍平均の `O(P + F)` へ刷新（色平均・丸め・マスク更新を完全維持）。
- **`BLENDER_VRCHAT_OPT_NORMALS_CORNER_ADJACENCY`** (Cat 2 · *Blelloch 1990* · `mesh_normals.cc:194,950`, `mesh_runtime.cc:117`): 頂点法線・コーナー混合での面内頂点走査 `Θ(m²)` を、オフセット付き頂点→コーナー／コーナー→面キャッシュ活用で `O(m)` 化。
- **`BLENDER_VRCHAT_OPT_BVH_PACKED_TRAVERSAL`** (Cat 2 · *Dammertz et al. 2008; Ylitie et al. 2017* · `BLI_kdopbvh.cc:67,1534,1841`): `BLI_kdopbvh` の兄弟 AABB・子インデックス連続パック（および 4-wide SoA 検証）により、Shrinkwrap / Snap / GN Raycast・Proximity / Cage Bake を横断高速化。条件付き後続：`BLENDER_VRCHAT_OPT_BVH_BINNED_SAH`（*Wald 2007*）、`BLENDER_VRCHAT_OPT_BVH_HLBVH`（*Karras 2012; Pantaleoni & Luebke 2010*）。
- **`BLENDER_VRCHAT_OPT_WELD_RADIUS_GRID`** (Cat 1 & 2 · *Teschner et al. 2003* · `BLI_kdtree.hh:121,673`, `mesh_merge_verts.cc:1810`): Merge by Distance（まず Geometry Nodes Mesh All から）を一様半径の空間ハッシュグリッド期待 `O(N + C)` へ刷新（現行の直列 KD-tree 最悪 `O(N²)` ピボットを回避）。
- **条件付き**：`BLENDER_VRCHAT_OPT_SOLIDIFY_COLLAPSE_ADJACENCY`（*Tarjan 1975* · `MOD_solidify_nonmanifold.cc:315`、`O(KE+AV)` の辺スキャンを隣接リスト＋Union-Find へ）、`BLENDER_VRCHAT_OPT_WEIGHTED_NORMAL_LOCAL_SORT`（`MOD_weighted_normal.cc:122,376`）、`BLENDER_VRCHAT_OPT_BAKE_MARGIN_BUCKETS`（*Dial 1969* · `texture_margin.cc:158,549`、Adjacent Faces のバケットキュー化・同距離タイ検証必須）。

### 6.4 アルゴリズム監査で明確に却下（Drop）したもの

- **Cycles 推定器変更（ReSTIR-DI / EARS / 適応サンプリング置換）**：有限サンプル分散・MIS・ライトリンク・独立カメラカットとの相互作用で実用等価性・保守性リスクが過大。
- **Cycles PLOC++ 汎用導入**：GPU 向けビルダーであり Embree/OptiX をカバーしない。
- **OIT / AO アルゴリズム置換**：Workbench / EEVEE の既存の合成順・見た目を変化させる。
- **JFA（Rong & Tan 2006）/ Euclidean EDT（Felzenszwalb & Huttenlocher 2012）によるベイクマージン置換**：Blender の層別色平均・UV 隣接面伝播と別問題であり非等価。
- **Decimate の単調 Radix Heap / デフォルト独立集合並列崩壊**：再計算コストの単調性破れおよび崩壊順・UV 挙動の変化。
- **ABF++ 全体 KKT 系への無条件 SPD ソルバ適用**：全 KKT は不定値。また SLIM は既に AMD+LDLT 使用済み。
- **汎用的な法線・三角分割・Subdiv・Mirror・Bevel の全面並列化／書換**：既に並列化・キャッシュ済み、または対角線変更でベイク・補間非等価を招く。
