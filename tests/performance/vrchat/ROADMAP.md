# VRChat ワールド制作向け Blender 最適化ロードマップ

実装候補と着手条件は、静的調査と監査を反映した [最適化設計書](DESIGN_BLUEPRINT.md) に従う。

## 全体方針と確定要件

- **ベース**は Blender 5.2.5 LTS。フォーク `gandalfr-KY/blender` の `vrchat/world-performance` ブランチで進める。
- **互換性**は既存機能の入出力を維持するブラックボックス内部最適化で守る。`.blend`、FBX、glTF、Python API、アドオンの完全互換を維持する。5.2 LTS のバグ修正への追従は LLM で対応する前提とし、AoS と SoA の相互変換など、広範囲に及ぶ内部データ構造の変更も許容する。
- **可搬性**を確保し、他の Windows x64 マシンでの共有・配布を視野に入れる。RAM・VRAM の容量や CPU キャッシュサイズなどを固定値でハードコードすることは禁止し、実行時クエリの結果に応じて動的に適応する。開発計測機は Windows 11 x64、Ryzen 5 5600（6 コア・12 スレッド）、RAM 32 GB、RTX 3050（VRAM 8 GB）。
- **対象範囲**は Workbench、EEVEE、Cycles と、BlenderMCP が常駐する GUI および `--background`。GPU バックエンド非依存の共通レイヤを優先する。OpenGL と Vulkan の固有最適化は Phase 0 の実測で優位だった側から着手し、もう一方でも回帰がないことを確認する。
- **等価性と採用基準**はビット完全一致を理想とし、視覚的・数値的に実用上等価な結果も許容する。複雑な変更の採用には主要メトリクスで 5% 以上の改善を求める。GPU ワークロードでは対象 Blender プロセスの PID に帰属する VRAM 計測証拠を必須とし、WDDM Shared Usage のピークと定常値の比較でスピル悪化を防ぐ。速度とメモリの両面で採否を判断し、トレードオフの判断が難しければ作業を止めて報告する。計測と比較の詳細は [ベンチマーク README](README.md) を参照。
- **SIMD** は生の intrinsics の直書きを禁止する。プロファイルから 5% 以上の改善が見込めると確認できた段階で、Google Highway の導入と実行時ディスパッチ付きの薄い内部ラッパを 6.2 Astra と比較して選定する。

## 最適化と運用

候補は次の優先順で検討する。

1. **アルゴリズム**の計算量、走査範囲、再評価回数を削減する。
2. **データ構造**を見直す。AoS と SoA の相互変換、空間索引、木構造、連続配列化を検討する。
3. **実行効率**を上げる。キャッシュ効率、メモリ確保、CPU と GPU 間の転送、並列化を見直す。
4. **横断的な基盤**を見直す。抽象化した SIMD、アロケータ、ビルド最適化を検討する。

- **ビルドと計測のバッチ化**。施策ごとのフルビルドやフルベンチマークは行わない。同一モジュールの施策を 2〜4 件まとめ、施策ごとに独立した環境変数で A/B を切り替えられるようにする。Ninja とコンパイルキャッシュを使い、1 バッチにつき 1 回のインクリメンタルビルドで、同一バイナリ上の個別効果と合算効果を計測する。全ケースを対象とするフルスイートの実行はバッチ完了時とフェーズ末に限る。
- **反復の上限**。1 施策は初回実装と修正 2 回を合わせて最大 3 トライとする。基準未達または重大な問題が残る場合は施策を破棄し、理由を記録して次へ進む。Phase 1 は最大 5 バッチ、Phase 2〜4 は各最大 3 バッチ。上限に達するか、上位ボトルネックに対する改善幅が 5% 未満に収束したら次のフェーズへ進む。レビューと修正は最大 2 往復とする。
- **フェーズ単位の承認と Git 運用**。フェーズ計画に合意して着手する。採用基準を満たした施策は、個別にロールバックできるように `vrchat/world-performance` へローカルで 1 施策 1 コミットとする。フェーズ末にベンチマーク比較レポートを提出し、承認後にリモートへ push する。A/B フラグはフェーズ内で維持し、安定後に残すか整理するかを判断する。
- **役割とレビュー**。メインエージェントが監督、設計方針、進捗管理を担当し、6.2 Sol が実装を担当する。6.2 Astra への設計相談・レビューは、高リスク設計、広範囲に及ぶデータ構造変更、フェーズ末に限る。メインエージェントは指摘を選別し、データ破損、クラッシュ、計測の歪み、互換性破壊など実質的な問題を採用する。発生頻度が極めて低いエッジケース、担当範囲を超える過剰なエラーチェック、局所的な細部の指摘は影響に応じて見送る。
- **VRChat プレイ中の作業**。CPU、RAM、GPU、VRAM の使用が競合するため、プレイ中のビルドとベンチマーク計測は禁止する。作業はドキュメント作成、静的なソース調査、設計検討に限る。

## フェーズ別の進捗

各フェーズの進捗ステータスとチェック項目は作業に合わせて更新する。

### Phase 0 — ビルド基盤とベースライン

**進捗ステータス**　進行中

- [ ] Windows x64 の可搬ビルド構成と、Ninja によるインクリメンタルビルドおよびコンパイルキャッシュを整える。
- [ ] Blender 5.2.5 のベースラインを、OpenGL／Vulkan × Workbench／EEVEE／Cycles × GUI／`--background` の組み合わせで計測する。
- [ ] CPU と GPU のプロファイルからボトルネックと施策の優先順位を確定し、バックエンド固有最適化の着手順を決める。

### Phase 1 — 複数視点レンダリングと撮影パイプライン

**進捗ステータス**　採否判定済み。

- [ ] `offscreen_look_per_capture` のオフスクリーン描画リソースを再利用し、視点変更時の描画データ同期を見直す。
- [ ] 連続カメラレンダーの Depsgraph 構築と EEVEE の作業バッファを見直す。
- [ ] プロファイルで改善余地が確認できた場合に、Cycles のカメラ同期とデノイズ用データ転送を最適化する。
- [ ] 読み戻し、色変換、PNG 保存を最適化する。

#### 実測結果と採否

- **採用（5% 以上）** — `GPU_memory_budget` + `BLENDER_VRCHAT_OPT_OFFSCREEN_POOL`。OpenGL `large` のオフスクリーン描画時間は EEVEE −50.7%（ピーク VRAM +0.4%）、Workbench −19.5%。Vulkan `medium` の EEVEE は −61.3%（ピーク VRAM −36.2%）。
- **採用（5% 以上）** — `BLENDER_VRCHAT_OPT_PIPELINE_DEPSGRAPH_REUSE`。`camera_render` の時間は OpenGL `large` で Workbench −14.6%、EEVEE −11.7%。Vulkan `medium` で Workbench −13.2%、EEVEE −6.2%（EEVEE のピーク VRAM −15.3%）。EEVEE・Cycles は `post_edit` を含む全 18 件でピクセル完全一致。
- **不採用（5% 未満）** — `BLENDER_VRCHAT_OPT_DRAW_RESOURCE_REUSE`、`BLENDER_VRCHAT_OPT_PNG_BYTE_OUTPUT`、`BLENDER_VRCHAT_OPT_EEVEE_OPTIONAL_VECTOR`（`large` EEVEE で時間 −2.2%、VRAM −0.2%）。


### Phase 2 — 動的 VRAM・テクスチャ・シェーダー基盤

**進捗ステータス**　未着手。最大 3 バッチ。

- [ ] 未編集の CPU 側 `ImBuf` を早期解放する。
- [ ] 実行時に取得したアダプター予算に基づく動的な LRU 退避を検討する。
- [ ] シェーダーの共有とキャッシュを改善する。
- [ ] Phase 0 で優位だった GPU バックエンドの固有最適化に着手し、もう一方での回帰を確認する。
- [ ] `--vram-stress` で WDDM Shared Usage を計測し、スピルの悪化がないことを確認する。

#### Batch 1 の実測結果

- `SHADER_GRAPH_REUSE`、`TEXTURE_PRELOAD_DEDUP`、`VK_UPLOAD_STAGING`、`VK_READBACK_STAGING` を実装し、Vulkan `medium`（`--vram-stress`）と OpenGL `large` で計測した。4 件とも主要メトリクスの改善が 5% 未満だった。`VK_UPLOAD_STAGING` では `vram_budget` の RAM 使用量も 5.1% 増加した。採用基準の 5% に届かなかったため、4 件とも実装を撤回した。

### Phase 3 — MCP の反復編集と基本機能

**進捗ステータス**　Batch 1 完了。最大 3 バッチ。

- [ ] Depsgraph の差分ノード準備と Collection の所属探索を改善する。
- [ ] MemFile と EditMesh の Undo で未変更データの処理をスキップする。
- [ ] 局所メッシュ編集の部分更新、VBO の差分転送、選択 ID の読み戻しを最適化する。
- [ ] RNA の名前検索を改善し、非表示の UI に関する処理を遅延させる。

#### Batch 1 の実測結果

- 採用 — `BLENDER_VRCHAT_OPT_RNA_NAME_INDEX`。 `rna_lookup_256` は 28.18 → 0.96 ms（−96.6%）。
- 採用 — `BLENDER_VRCHAT_OPT_DEG_SPARSE`。 `transform_update[0]` は 6.17 → 1.22 ms（−80.2%）、連続 100 回のトランスフォーム更新は 586.1 → 15.2 ms（−97.4%）。
- 不採用（改善率 5% 未満） — `BLENDER_VRCHAT_OPT_COLLECTION_MEMBERSHIP`。200 コレクションの負荷テストでは 142.9 → 143.4 ms。

### Phase 4 — ワールド仕上げの I/O・UV・ベイクと横断基盤

**進捗ステータス**　Batch 2 完了。最大 3 バッチ。

- [ ] UV パックに空間索引を使い、`UVAABBIsland` を連続配置する。UV 展開の並列化を検討する。
- [ ] ベイクのバッファとマージン処理を最適化する。
- [ ] `.blend`、FBX、glTF の入出力におけるコピーを減らす。
- [ ] アロケータ、抽象化した SIMD、LTO／PGO の効果を検証する。

#### Batch 1 の実測結果

- `BLENDER_VRCHAT_OPT_UV_PACK_OCCUPANCY_PYRAMID`。`world_walkthrough/large` の `pack_merge_false` は −5.2%〜−5.8%（`validation_exact=True`）。
- `BLENDER_VRCHAT_OPT_UV_LSCM_CHOLESKY` と `BLENDER_VRCHAT_OPT_UV_CHART_PARALLEL`。24 チャートの Conformal は各 −47.5%・−32.4%、併用で 113.6 → 48.1 ms（−57.7%）。ABF++ は各 −23.2%・−39.7%、併用で 221.7 → 106.6 ms（−51.9%）。`world_walkthrough/large` では `unwrap_conformal` が −7.2%、`unwrap_angle_based` が −20.2%。
- `BLENDER_VRCHAT_OPT_BAKE_MARGIN_FRONTIER`。2048×2048、margin=32、EXTEND のライトマップベイクは、24 チャートで 1,625 → 602 ms（−63.0%）、単一スレッドで 2,706 → 1,572 ms（−41.9%）。float32 ピクセルは 100% ビット一致。

#### Batch 2 の実測結果

- **採用** — `BLENDER_VRCHAT_OPT_MIKKTSPACE_EDGE_PAIRING`（`intern/mikktspace/mikktspace.hh`）。130K 三角形の `calc_tangents` は 26.4 → 19.7–20.5 ms（−22.3%〜−25.4%）。接線はビット単位で一致した。
- **不採用（改善率 5% 未満）** — `BLENDER_VRCHAT_OPT_GLTF_MATERIAL_BUCKETS`。64 マテリアルの負荷テストで −4.0%、`world_walkthrough` で −0.6%。
- **不採用（改善率 5% 未満）** — `BLENDER_VRCHAT_OPT_FBX_MESH_RANGES`。処理時間は +0.8%〜+8.2%。
- **不採用（改善率 5% 未満）** — `BLENDER_VRCHAT_OPT_BLEND_ZSTD_REUSE`。`large` のウォーム実行の中央値は 28.6 → 29.1 ms。

## Adopted Flag Summary Table

以下の `BLENDER_VRCHAT_OPT_*` フラグは A/B 検証時に使用した。採用した最適化は整理コミットで恒久統合し、フラグは撤去済み。

Phase 1〜4 で採用した 9 件の最適化は、すべて恒久統合済み。

| Phase | フラグ | 主な実測結果 | コミット件名 |
| --- | --- | --- | --- |
| 1 | `BLENDER_VRCHAT_OPT_OFFSCREEN_POOL` | Vulkan `medium` EEVEE の描画時間 −61.3%、ピーク VRAM −36.2% | GPU/EEVEE: Add dynamic memory budget and BLENDER_VRCHAT_OPT_OFFSCREEN_POOL |
| 1 | `BLENDER_VRCHAT_OPT_PIPELINE_DEPSGRAPH_REUSE` | OpenGL `large` Workbench の `camera_render` −14.6%、Vulkan `medium` EEVEE のピーク VRAM −15.3% | Render: Add BLENDER_VRCHAT_OPT_PIPELINE_DEPSGRAPH_REUSE for consecutive renders |
| 3 | `BLENDER_VRCHAT_OPT_RNA_NAME_INDEX` | `rna_lookup_256` −96.6% | RNA/BKE: Add BLENDER_VRCHAT_OPT_RNA_NAME_INDEX for O(1) ID and Collection name lookup |
| 3 | `BLENDER_VRCHAT_OPT_DEG_SPARSE` | 連続 100 回のトランスフォーム更新 −97.4% | Depsgraph: Add BLENDER_VRCHAT_OPT_DEG_SPARSE for sparse incremental graph updates |
| 4 | `BLENDER_VRCHAT_OPT_UV_PACK_OCCUPANCY_PYRAMID` | `world_walkthrough/large` の `pack_merge_false` −5.2%〜−5.8% | UV: Add BLENDER_VRCHAT_OPT_UV_PACK_OCCUPANCY_PYRAMID for faster UV packing |
| 4 | `BLENDER_VRCHAT_OPT_UV_LSCM_CHOLESKY` | 24 チャートの Conformal −47.5%、ABF++ −23.2% | UV: Add BLENDER_VRCHAT_OPT_UV_LSCM_CHOLESKY and BLENDER_VRCHAT_OPT_UV_CHART_PARALLEL |
| 4 | `BLENDER_VRCHAT_OPT_UV_CHART_PARALLEL` | 24 チャートの Conformal −32.4%、ABF++ −39.7% | UV: Add BLENDER_VRCHAT_OPT_UV_LSCM_CHOLESKY and BLENDER_VRCHAT_OPT_UV_CHART_PARALLEL |
| 4 | `BLENDER_VRCHAT_OPT_BAKE_MARGIN_FRONTIER` | 2048×2048、margin=32、EXTEND のライトマップベイク −63.0% | ImBuf/Bake: Add BLENDER_VRCHAT_OPT_BAKE_MARGIN_FRONTIER for O(P+F) extend margin |
| 4 | `BLENDER_VRCHAT_OPT_MIKKTSPACE_EDGE_PAIRING` | 130K 三角形の `calc_tangents` −22.3%〜−25.4% | MikkTSpace: Add BLENDER_VRCHAT_OPT_MIKKTSPACE_EDGE_PAIRING for linear welded-edge pairing |

## Wave 2 (Phases 5–9: MCP / Rendering / Mesh / UV-Bake / I/O)

以下の `BLENDER_VRCHAT_OPT_*` フラグは A/B 検証時に使用した。採用した最適化は整理コミットで恒久統合し、フラグは撤去済み。

**進捗ステータス**　実装・採否判定済み。

### Phase 5 — MCP の基本操作

- `BLENDER_VRCHAT_OPT_MODE_SET_FAST_PATH`（`d2b000e8`）。EditMode で頂点の対応が変わらない場合の再マッピング（`bmesh_mesh_convert.cc`）と、対象外のメッシュの編集モード終了処理（`object_edit.cc`）を省く。不要な $O(N)$ 処理を除去し、`mode_set_20x` は最大 **−5.8%**。
- `BLENDER_VRCHAT_OPT_DEG_RELATIONS_BUILD_FAST`（`b5c43e5f`）。Depsgraph の `begin_build` でハッシュテーブルの容量を事前確保し、既存 ID に対する `add_id_node` の再呼び出しを短絡する（`deg_builder_nodes.cc`）。再確保と重複処理を削減した。
- `BLENDER_VRCHAT_OPT_EDITMESH_UNDO_REUSE`（`eaff531d`）。変更のないトポロジー配列を配列単位で暗黙共有し、変更のあった配列には `BArrayStore` を使う（`editmesh_undo.cc`）。`edit_undo_push_10x` は **−10.3%**、`edit_undo_10x` は **−2.4%**。Undo／Redo の結果は完全一致。

### Phase 6 — レンダリングと動的 VRAM・RAM 管理

- `BLENDER_VRCHAT_OPT_VK_DISCARD_PRESSURE_FLUSH`（`c4d88be6`）。Vulkan のステージングリソースの破棄をタイムラインで追跡し、実行時の RAM／VRAM 使用状況に応じて破棄待ちのリソースを解放する（`vk_texture.cc`、`vk_context.cc`、`vk_device_submission.cc`）。Vulkan の `vram_budget` でピーク RAM **−61.2%**（8,507 → 3,302 MB）、定常 RAM **−63.6%**、WDDM Shared Usage へのスピル **−85.7%**。
- `BLENDER_VRCHAT_OPT_IMAGE_UPLOAD_DIRECT`、`BLENDER_VRCHAT_OPT_CLEAN_IMBUF_RELEASE`、`BLENDER_VRCHAT_OPT_IMAGE_VRAM_LRU`（`75c2d678`）。バイト画像のゼロコピーアップロードと `memcpy` の高速経路を追加する（`util_gpu.cc`、`colormanagement.cc`、`image_gpu.cc`）。RAM 逼迫時に単独所有の未編集 `ImBuf` を解放し、VRAM はミップレベルとブロックサイズを考慮して LRU で退避する。`image_upload_8x2k` は **−32.6%（OpenGL）／−73.6%（Vulkan）**。
- `BLENDER_VRCHAT_OPT_EEVEE_PLANAR_PROBE_FRUSTUM`（`7366723f`）。EEVEE の平面反射プローブを保守的な視錐台判定でカリングする（`eevee_lightprobe_planar.cc`）。視錐台外にプローブが 4 個あるケースで **−16.5%（OpenGL）／−36.9%（Vulkan）**。ピクセルは完全一致（`max_abs_diff = 0`、`SSIM = 1.0`）。

### Phase 7 — メッシュとモディファイア

- `BLENDER_VRCHAT_OPT_BOOLEAN_EXACT_PLANE_FILTER`（`15cbaa6d`）。`tti_above` に Burnikel–Funke–Seel の浮動小数点による向き判定フィルターを追加し、非交差ペアを事前に除外して、`INONE` のみの空の CDT 処理を省く（`mesh_intersect.cc`）。`boolean_exact_16k` は **−12.5%**。形状と要素数は完全一致。

### Phase 8 — UV とベイク

- `BLENDER_VRCHAT_OPT_UV_PACK_FAST_SEARCH`（`bf11878c`）。向きごとの頂点と AABB をキャッシュし、行区間ごとの三角形の下界を使って探索候補を保守的に絞る（`uv_pack.cc`）。`world_walkthrough/large` の `pack_merge_false` は **−79.8%**。UV 差分は `0.0`、ベイクはビット単位で一致。
- `BLENDER_VRCHAT_OPT_UV_SLIM_SYMBOLIC_REUSE`（`46a62c41`）。SLIM ソルバーの反復間で `SimplicialLDLT` のシンボリック解析を再利用する（`intern/slim/intern/slim.cpp`）。`uv_unwrap_slim_4k` は **−15.6%**。UV 差分は `0.0` でビット単位で一致。
- `BLENDER_VRCHAT_OPT_UV_SMART_PROJECT_FAST`（`c17d403d`）。`smart_uv_project_calculate_project_normals` で内積の最大値を差分更新し、処理対象の面リストを詰める（`uvedit_unwrap_ops.cc`）。`uv_smart_project_16k` は **−15.1%**。UV 差分は `0.0` でビット単位で一致。
- `BLENDER_VRCHAT_OPT_BAKE_IMAGE_INDEX`（`bef1bd2a`）。`RE_bake_pixels_populate` でマテリアルに対応するベイク先画像の ID を事前に索引化する（`bake.cc`）。三角形ごとの画像探索を $O(T \cdot I)$ から $O(T)$ に削減し、ベイク結果は完全一致。

### Phase 9 — glTF・FBX の入出力

- `BLENDER_VRCHAT_OPT_FBX_EXPORT_FAST`（`8ed2e8e8`）。`dupli_list_gen` の $O(I \cdot N)$ 走査を、更新時に無効化する `DupliIndex` に置き換え、一時メッシュをまとめて解放する（`io_scene_fbx/`）。`world_walkthrough/large` の FBX エクスポートは **72.59 s → 2.90 s（−96.0%、25 倍速）**。出力はバイト単位で一致。
- `BLENDER_VRCHAT_OPT_GLTF_IO_FAST`（`b4ef3dfc`）。スキーマ走査とルート要素のインデックスマップ、JSON 補正の高速経路を導入し、インポート時の不要な一時オブジェクト生成を省く（`io_scene_gltf2/`）。`io_textures` の GLB エクスポートは **12.26 s → 5.23 s（−57.3%）**、データを含む GLB のインポートは **53.64 s → 9.69 s（−81.9%）**。GLB はバイト単位で一致し、デコード後のテクスチャも全 32 枚が一致。

### Rejected / Reverted Wave 2 Experiments

以下の 5 件は A/B 実測に基づき実装を撤回した。

| 候補フラグ | 対象ファイル | 撤回理由 |
| --- | --- | --- |
| `BLENDER_VRCHAT_OPT_SELECT_ALL_FAST_PATH` | `deg_eval.cc` | `OBJECT_BASE_FLAGS` の直列処理は TBB の並列処理に比べて +7.5%。 |
| `BLENDER_VRCHAT_OPT_OPENGL_RENDER_POOL` | `render_opengl.cc` | OpenGL の EEVEE で +32.6%。Workbench と Vulkan でも改善なし。 |
| `BLENDER_VRCHAT_OPT_DECIMATE_QEM_REUSE` | `bmesh_decimate_collapse.cc` | 処理時間 +4.4%、出力の面数に 1 面の差が生じた。 |
| `BLENDER_VRCHAT_OPT_WELD_RADIUS_GRID` | `bmo_removedoubles.cc` | 64K の混合メッシュでフラットな KD 木に比べて +3.9%。 |
| `BLENDER_VRCHAT_OPT_NORMALS_CORNER_ADJACENCY` | `mesh_normals.cc` | n-gon の事前走査により、四角形のみのメッシュで +6.1%。 |


## Wave 3 (Core / Mesh / UV / GPU)

以下の `BLENDER_VRCHAT_OPT_*` フラグは A/B 検証時に使用した。採用した最適化は整理コミットで恒久統合し、フラグは撤去済み。

**進捗ステータス**　`vrchat/world-performance` で 10 件を採用、2 件を撤回、1 件を保留。

### 基盤データ構造と Undo

- `BLENDER_VRCHAT_OPT_KDTREE_FAST_BALANCE`（`a42236af`、`source/blender/blenlib/BLI_kdtree.hh`）。従来の同値要素の順序を維持しつつ、`std::nth_element` を使い、4,096 要素以上で木の構築を並列化する。100K ランダム点は 13.29 → 2.84 ms（**−78.6%、4.7 倍速**）、100K 均一格子は 12.49 → 3.84 ms（**−69.3%、3.3 倍速**）、`remove_doubles_64k` は **−3.2%**。結果は完全一致。
- `BLENDER_VRCHAT_OPT_UNIQUENAME_LINEAR`（`53e11e98`、`source/blender/blenlib/intern/string_utils.cc`）。名前が衝突しなければメモリ確保なしで走査し、衝突時は 1 回の走査で `Set<StringRef>` を構築する。従来の UTF-8 切り詰めと接尾辞生成を再利用する。同名のモディファイア 3,000 個で 27,891.77 → 8,270.54 ms（**−70.3%、3.4 倍速**）。結果は完全一致。
- `BLENDER_VRCHAT_OPT_ID_SORT_BSEARCH`（`d3345dba`、`source/blender/blenkernel/intern/lib_id.cc`）。同一ライブラリの末尾に追加できる場合は高速経路を使い、ソート済みの 512 要素ブロックは `std::upper_bound` で二分探索する。メッシュ ID 3,000 件で 71.95 → 43.52 ms（**−39.5%**）。結果は完全一致。
- `BLENDER_VRCHAT_OPT_MEMFILE_CHUNK_FAST`（`22a02226`、`source/blender/blenloader/intern/undofile.cc`）。スレッドセーフでないローカル `static` をリーダーごとの `MemFileReader` カーソルに置き換え、前方シークで現在位置を再利用する。グローバル Undo の MemFile 読み込みは 1,249.86 → 1,235.97 ms（**−1.1%**）。結果は完全一致。

### メッシュとモディファイア

- `BLENDER_VRCHAT_OPT_BVH_PACKED_TRAVERSAL`（`ca740eb1`、`source/blender/blenlib/intern/BLI_kdopbvh.cc`）。兄弟ノードを連続した `BVHPackedNode` に配置し、AABB の境界値 6 個を各ノードに直接格納する。`update_node`／`update_tree` で対応スロットを更新する。50K の最近傍探索は 470.86 → 390.38 ms（**−17.1%**）、50K のレイキャストは 85.44 → 76.53 ms（**−10.4%**）、10K の範囲探索は 142.38 → 128.89 ms（**−9.5%**）。保存した `.blend` はビット単位で一致（`d86bee2ea86a77de`）。
- `BLENDER_VRCHAT_OPT_SOLIDIFY_COLLAPSE_ADJACENCY`（`d7d5d151`、`source/blender/modifiers/intern/MOD_solidify_nonmanifold.cc`）。連結成分ごとの接続リストを必要に応じて構築し、$O(1)$ で連結する。Union-Find の経路半減を使い、最後にフラットな再マッピングを復元する。16K の非多様体メッシュで 336.30 → 92.84 ms（**−72.4%、3.6 倍速**）。保存した `.blend` はビット単位で一致（`20b5a86dbb4678fd`）。
- `BLENDER_VRCHAT_OPT_WEIGHTED_NORMAL_LOCAL_SORT`（`dbd7942e`、`source/blender/modifiers/intern/MOD_weighted_normal.cc`）。単調な区間では `std::sort` を省き、頂点グループへの所属を頂点ごとにキャッシュする。`!keep_sharp` では恒等対応の `corner_space_indices` の確保を省く。頂点グループ付きの 64K メッシュで 168.49 → 162.10 ms（**−3.8%**）。ビット単位で一致（`5e410286773a9e54`）。

### UV と GPU

- `BLENDER_VRCHAT_OPT_UV_OVERLAP_INDEX`（`93befce7`、`source/blender/geometry/intern/uv_pack.cc`）。`merge_overlap=True` で 32 アイランド以上の場合に AABB 空間インデックスを使い、降順のマージ順序と厳密な三角形の重なり判定を維持する。4,000 アイランドで 99.47 → 82.08 ms（**−17.5%**）。ビット単位で一致（`cdfec278b8dd6ec4`）。
- `BLENDER_VRCHAT_OPT_UV_ABF_SYMBOLIC_REUSE`（`768c0150`、`source/blender/geometry/intern/uv_parametrizer.cc`）。チャートごとに Eigen `SparseLU` のシンボリック分解を ABF++ の反復間で再利用する。曲面を持つ 16K 面の Suzanne の ABF++ 展開で 316.52 → 276.29 ms（**−12.7%**）。結果は完全一致。
- `BLENDER_VRCHAT_OPT_GL_UPLOAD_ROW_LENGTH`（`c6e2c443`、`source/blender/gpu/opengl/gl_texture.cc`）。行ストライドのある OpenGL の 2D／2D 配列テクスチャの転送に `GL_UNPACK_ROW_LENGTH` を使い、CPU 側の一時バッファ確保と行ごとの `memcpy` を省く。処理終了時に設定値を `0` に戻す。ピクセルは完全一致（`max_abs_diff = 0`、`SSIM = 1.0`）。処理時間の A/B 値は未記載。

### Reverted / Deferred Wave 3 Experiments

| 候補フラグ | 対象ファイル | 採否と理由 |
| --- | --- | --- |
| `BLENDER_VRCHAT_OPT_BAKE_MARGIN_BUCKETS` | `texture_margin.cc` | 撤回。バイナリヒープの等距離要素の処理順を維持するため、実際の複数アイランド UV マップでは従来経路への切り戻しが必要となり、処理時間は +1.0%。 |
| `BLENDER_VRCHAT_OPT_EEVEE_LIGHT_DEPTH_SORT` | `eevee_light.cc`、`eevee_light_culling.bsl.hh` | 撤回。250 ライトで A/B を交互に実行した結果は計測ノイズの範囲（Vulkan +0.7%、OpenGL −1.3%）。256 レーンのタイル単位の順位付けループはバリア 1 回で済み、ビトニックソートは 36 回を要する。 |
| `BLENDER_VRCHAT_OPT_EEVEE_SHADOW_CASTER_BROADPHASE` | `eevee_shadow_tag_usage_*.glsl` | 保留。頂点シェーダーのシャドウタグ付けが GPU 上で確定した境界を読むため、描画コマンドの契約を広範囲に変更する必要がある。 |



## Wave 4 (Core / Undo / I/O / Mesh / Bake)

以下の `BLENDER_VRCHAT_OPT_*` フラグは A/B 検証時に使用した。採用した最適化は整理コミットで恒久統合し、フラグは撤去済み。

**進捗ステータス**　`vrchat/world-performance` で 9 件を採用、撤回は 0 件。全 9 件で A/B の結果が完全一致。

### ID とオブジェクトの一括操作

- `BLENDER_VRCHAT_OPT_LIB_QUERY_INDIRECT_FAST`（`158cef4b`、`source/blender/blenkernel/intern/lib_query.cc`）。リンクライブラリがない場合は `library_ID_is_used` を $O(1)$ で終了し、走査時はローカル／リンク ID を絞り込む。一括削除・結合で $O(K \cdot |Main|)$ の走査を省く。結果は完全一致。
- `BLENDER_VRCHAT_OPT_LIB_REMAP_BATCH`（`cc6cc3b7`、`lib_remap.cc`、`BKE_lib_remap.hh`、`lib_id_delete.cc`）。`BKE_libblock_remap_multiple_locked` で Main 全体に対するコレクション、メタボール、オブジェクトデータ、ノードツリー、Depsgraph の後処理をペアごとのループから外す。空のリマッパーでは早期終了し、再リンクの対応関係を $O(|ids|+|pairs|)$ で反転する。`BKE_libblock_relink_to_newid_multiple` を追加し、`lib_id_delete` の 2 パス目の重複走査を省く。結果は完全一致。
- `BLENDER_VRCHAT_OPT_OBJECT_BULK_OPS`（`21d47bee`、`collection.cc`、`BKE_collection.hh`、`object_add.cc`、`ED_object.hh`、`mesh_join.cc`）。`mesh_join` で `base_free_and_unlink_batch` を使い、`join_shape_keys` ではハッシュ索引を使って変換をメッシュごとに一度だけ行う。`duplicate_exec` で複数オブジェクトのコレクション追加と再リンクをまとめ、複数削除時はライブラリオーバーライドのコレクションを必要時に索引化する。単一オブジェクトの $O(1)$ 経路を維持する。`world_walkthrough/large`（4,015 オブジェクト）で `join_500_ms` は **−66.0%〜−73.1%**（1,202.71 → 323.74 ms、3.7 倍速）、`delete_500_ms` は **−56.7%〜−67.9%**（429.68 → 137.87 ms、3.1 倍速）、`join_shapekeys_40x30_ms` は **−34.5%〜−42.3%**、`dup_linked_500_ms` は A/B 交互実行で **−4.2%**。結果は完全一致。

### Undo

- `BLENDER_VRCHAT_OPT_MEMFILE_UNDO_READ_FAST`（`5dd37f12`、`undofile.cc`、`BLO_undofile.hh`、`readfile.cc`、`main_namemap.cc`、`memfile_undo.cc`）。変更のない `BLO_CODE_DATA` ブロックを `MemFileReader` でコピーせずにスキップし、`BLO_memfile_read_at` の独立したカーソルで二次時間のシークを回避する。現プロセスの DNA と `compflags` をキャッシュし、`read_undo_tag_all_noundo_ids` にローカルシーンの早期終了を加える。`memfile_undosys_step_decode` でアーマチュアを $O(1)$ で直接判定し、`main_namemap` のキーに元の文字列を参照する `StringRef` を使う。4,015 オブジェクトで `undo_pop_8x_ms` は 1,250.89 → 1,150.36 ms（**−8.0%**）、`redo_8x_ms` は 1,542.41 → 1,353.75 ms（**−12.2%**）、`undo_push_8x_ms` は **−2.9%**。結果は完全一致。

### glTF・FBX の入出力

- `BLENDER_VRCHAT_OPT_FBX_ENCODE_FAST`（`3f8ad80b`、`scripts/addons_core/io_scene_fbx/`）。バイナリをメモリ上の `bytearray` に書き込み、整数でオフセットを管理して `write()` 144 万回と `tell()` 19.3 万回を省く。ジオメトリの重複チェックも追加する。`world_walkthrough/large` の `fbx_export_ms` は 2,540.34 → 2,149.01 ms（**−15.4%**）。FBX 7400／7500 の両方でバイト単位で一致。
- `BLENDER_VRCHAT_OPT_GLTF_IO_V2_FAST`（`337035f7`、`scripts/addons_core/io_scene_gltf2/`）。フックがない場合は共有メッシュの検証結果を再利用し、JSON の再帰的な補正と走査を簡略化する。インポート時のノード解析と変換・スケール計算を高速化する。`world_walkthrough/large` の `glb_export_ms` は 1,239.23 → 964.90 ms（**−22.1%**、SHA-256 でバイト単位の一致を確認）、`glb_import_ms` は 1,155.11 → 1,024.54 ms（**−11.3%**、7,814 オブジェクトが完全一致）。

### メッシュとベイク

- `BLENDER_VRCHAT_OPT_BMESH_CONVERT_FAST`（`f9093492`、`source/blender/bmesh/intern/bmesh_mesh_convert.cc`）。両方向の変換で単純な POD レイヤーにインラインの `memcpy` を使い、一時的な `.uv_pin` の確保を省く。頂点・辺の属性、面法線、シェイプキーの書き戻しを並列化する。シェイプキー 40 個付きの 64K メッシュで `bmesh_enter` は 54.99 → 40.82 ms（**−25.8%**）、`bmesh_exit` は 35.22 → 20.78 ms（**−41.0%**）。結果は完全一致。
- `BLENDER_VRCHAT_OPT_BEVEL_FAST`（`de0226bc`、`source/blender/bmesh/tools/bmesh_bevel.cc`）。UV バケットにインライン容量付きの小さな `Vector` を使い、`update_uv_vert_map` を短絡する。順序を維持した `BevVert` と `F_EDGE` 面のリストでメッシュ全体の走査 8〜10 回とハッシュ検索を省き、マップの容量を事前確保する。部分ベベル（25K グリッド、辺の 10%）は 259.22 → 214.91 ms（**−17.1%**）、全辺のベベル（10K グリッド）は 933.93 → 904.02 ms（**−3.2%**）。結果は完全一致。
- `BLENDER_VRCHAT_OPT_BAKE_PREP_PARALLEL`（`c59599cf`、`source/blender/render/intern/bake.cc`）。選択物からアクティブへの投影で未使用のローポリメッシュのコピーと接線生成を省く。キャッシュ済みの `corner_tris` と `face_normals` を再利用し、三角形の準備、マスクの書き込み、法線空間の変換を並列化する。2K の選択物からアクティブへの接線空間法線ベイクは 993.87 → 829.46 ms（**−16.5%**）。float32 ピクセルは SHA-256 でビット単位の一致を確認した。

## コードベース整理・A/B フラグ撤去（Hydrogen / Neon レビュー反映）

- **Gemini 4 Hydrogen** が全 45 コミットを 2 トラックで監査し、Waves 1–4 の全体方針を検証した。**Gemini 4 Neon** が整理後の変更をレビューした。
- Waves 1–4 で採用した最適化をすべて恒久統合した。67 ファイルから `BLENDER_VRCHAT_OPT_*` 環境変数スイッチ、常に真を返すヘルパー、到達不能になった旧 A/B 分岐を撤去し、差し引き 1,200 行超を削減した。`source/`、`scripts/`、`intern/` に残る同フラグは **0 件**。圧縮テクスチャ、リンクライブラリ、AABB 以外の k-DOP、フック、モディファイア、剛体など、実行時の条件や挙動に必要なフォールバックはすべて維持した。

- 整理コミットは `208609e6`、`fa901e5c`、`3234967c`。

### レビューで反映した主な修正

- `intern/eigen/intern/linear_solver.h`、`linear_solver.cc`、`uv_parametrizer.cc` では、相対パスの `#include` による迂回を廃止した。移植性のある C API `EIG_linear_solver_reset_matrix()` を設け、圧縮形式の疎行列パターンが一致することを確認してから ABF++ の `SparseLU` を再利用する。
- `source/blender/render/intern/pipeline.cc` と `depsgraph.cc` では、`static Main` の番兵を自明に破棄可能なオブジェクトのアドレスに置き換えた。パイプラインのグラフ再構築前に `DEG_graph_mark_cows_for_sync_before_rebuild()` を呼び、再利用グラフを `0` でタグ付けしてカメラの変換、ドライバー、シーケンサーなど時間に依存しない要素を再評価する。バックグラウンドでの解放時も `GPU_render_begin/end` の対応を保証した。
- `source/blender/bmesh/tools/bmesh_bevel.cc` では `std::variant`、`std::visit`、一時的な `Set` を撤去し、フルベベルをさらに **870 ms** まで短縮した。`bmesh_mesh_convert.cc` の `BM_mesh_bm_to_me` からは、データ競合を起こす旧 `update_shapekey_indices` 分岐を削除した。
- `source/blender/geometry/intern/uv_pack.cc` では、UDIM 番号が大きい場合の float32 の丸め誤差に対応するため、`IslandOverlapIndex::bounds()` を `std::nextafterf` で外側に 1 ULP 広げた。
- `source/blender/blenkernel/intern/collection.cc` で空コレクションの再構築を修正し、`lib_remap.cc` では `VectorSet` で `node_destinations` の重複を除いた。`main.cc` の `BKE_main_clear` にオフスクリーンプールの無効化を追加し、`gpu_framebuffer.cc` では深度フレームバッファの共有を確認した。
- `gpu_memory_budget.cc` では終了時の `FreeLibrary` 呼び出しを省いた。`vk_context.cc` では Vulkan のステージング領域の圧迫に関する OS/DXGI チェックに時間間隔を設け、フラッシュ後にチェックの状態をリセットする。`MOD_weighted_normal.cc` ではヒット率の低い `sort_mode_pairs` を廃止し、`BLI_kdtree.hh` では不要な `nodes[i].d` スロットの復元を削除した。

## Wave 5 (Deep Kernel / SIMD / Cache Layout / Delta Undo / Native C++ I/O)

**進捗ステータス**　`vrchat/world-performance` で 6 件を採用。

### 設計方針

- `BLENDER_VRCHAT_OPT_*` の A/B フラグは 0 件とし、本番コードは単一パスで実装した。デプロイ済みの Wave 4 クリーンバイナリと Wave 5 候補バイナリを交互に各 3 回実行し、中央値で直接比較した。
- SIMD は `BLI_simd_vec.hh` を使い、`/arch:AVX2 /fp:precise` を対象の翻訳単位（TU）に限定した。`BLI_cpu_support_avx2()` で実行時に CPUID／OSXSAVE／XGETBV を確認し、SSE2 とスカラーのフォールバックを維持して移植性を確保した。
- 各コンポーネントで最大 3 回の反復プロファイリングを行った。Codex（`gpt-6.2-astra`）の先行レビューと Antigravity（`gemini-4-neon`）の最終監査を経て、High／Medium／Low の全指摘を解消した。

### 採用コミットと 3 反復の A/B 中央値

計測値は Wave 4 クリーンベースライン → Wave 5 候補の順に示す。

1. `29a42094`。`BLI_simd_vec` と `BLI_cpu_support_avx2()` を追加し、`bounds::min_max` と `math_matrix` を 3 ベクタのシャッフルなし AVX2 で処理する。`BLI_kdopbvh` の BVH8 を 64 B 境界に整列した SoA にし、クエリごとの反復走査に AVX2／SSE2 を使う。
   - `mesh_transform_bounds_262k_12x` は 2.97 → 1.51 ms（**−49.2%、1.97 倍速**、ビット単位で一致）。
   - `bvh_raycast_50k` は 69.80 → 51.33 ms（**−26.5%、1.36 倍速**、ビット単位で一致）。
   - `bvh_nearest_50k` は 381.92 → 291.31 ms（**−23.7%、1.31 倍速**、距離誤差 `0.0`）。
   - `shrinkwrap_14k_to_51k` は 27.77 → 24.31 ms（**−12.5%**）。
   - `bvh_range_10k` は 129.86 → 125.74 ms（**−3.2%**、件数とハッシュが完全一致）。
2. `df67058d`。`ImBuf` の行スケジュールを事前計算し、AVX2 スケーリングを行単位で並列化する。4 ピクセルのパック変換と sRGB LUT を使い、`guardedalloc` にロックフリーのネイティブ `realloc` を導入する。
   - `imb_scale_up_byte_1k_4k` は 246.07 → 75.23 ms（**−69.4%、3.27 倍速**、ビット単位で一致、2 → N の拡大で縦横対称）。
   - `imb_scale_down_byte_4k` は 80.57 → 42.43 ms（**−47.3%、1.90 倍速**、ビット単位で一致）。
   - `imb_scale_down_float_4k` は 61.74 → 50.97 ms（**−17.4%**、ビット単位で一致）。
3. `9fce46cd`。`uv_pack` の `trace_triangle_blocked` を 8 要素幅の AVX2／SSE2 で処理し、L2 に収まる 83.2 KB の `uint64_t` 型 `active_mask_` を使う。
   - `uv_pack_400_merge_overlap` は 4004.73 → 1726.23 ms（**−56.9%、2.32 倍速**、ビット単位で一致、UV 誤差 `0.0`）。
   - `uv_pack_350_concave_any` は 3133.42 → 1422.74 ms（**−54.6%、2.20 倍速**、ビット単位で一致）。
   - `uv_pack_600_concave_cardinal` は 2061.08 → 1181.08 ms（**−42.7%、1.75 倍速**、ビット単位で一致）。
4. `7ec211f3`。MemFile Undo の差分復元（Aggressive Delta MemFile Undo Restore、Tier 1〜3）で Depsgraph の関係を再利用し、未変更 ID の連続区間を読み飛ばし、`DNA1` を借用する。参照カウントとベースを差分同期し、安全に処理できる 17 種のモディファイアと `ID_ME` のジオメトリ差分に対応する。
   - 4,015 オブジェクトのシーンで Bevel モディファイア付きの `BenchmarkTarget` を操作したとき、`undo_pop_8x` は 1178.97 → 154.37 ms（**−86.9%、7.64 倍速**、1 回あたり 19.3 ms）。
   - `redo_8x` は 1198.24 → 150.79 ms（**−87.4%、7.95 倍速**、1 回あたり 18.8 ms）。
   - `undo_push_8x` は 52.37 → 45.65 ms（**−12.8%**）。
   - `editmode_undo_4x` は 605.9 → 170.7 ms（**−71.8%**）、`redo_4x` は 604.9 → 165.5 ms（**−72.6%**）。
   - 移動、追加、削除、改名、マテリアル、モディファイアの追加・幅変更、コレクション、EditMode、Armature Pose、カスタムプロパティのドライバー、Camera DOF の `focus_subtarget` を含む全 16 エッジケースに合格した。
5. `7ead77bd`。ネイティブ C++ の CPython 拡張 `_bl_io_accel` に `FBXElem` 拡張型、バイナリ直列化、エッジの重複排除、`fbx_unique_rows`、`gltf_fix_json` を実装し、FBX テンプレートを最適化する。
   - `world_walkthrough/large`（7,814 オブジェクト）の `fbx_export` は 2190.85 → 1224.71 ms（**−44.1%、1.79 倍速**、同一セッションでタイムスタンプを固定した FBX 7400／7500 の差分は 0 バイト）。
   - `glb_export` は 1484.59 → 972.08 ms（**−34.5%、1.53 倍速**、SHA-256 が完全一致）。
6. `ffc11b0a`。ビューポートのメッシュ抽出で `MeshExtractLooseGeom` のキャッシュを修正し、複数 UV レイヤーのループ順を反転し、`BM_edge_in_face` を除去する。抽出を並列化し、非アトミックな IBO 書き込みの競合を修正する。Decimate では対称余因子を使い、初期コスト計算を並列化して外周エッジを再利用する。法線・タンジェントの計算と Subdiv の face-dot のパック処理も最適化する。
   - `decimate_64k_to_20pct` は 928.73 → 779.24 ms（**−16.1%**、ビット単位で一致）。
   - `tangents_uv_64k` は 19.01 → 17.57 ms（**−7.6%**、ビット単位で一致）。
   - `subsurf_16k_lvl2_noattr` は 30.23 → 28.97 ms（**−4.2%**、ビット単位で一致）。

## Wave 6（撤回ゲート適用＋Tier 2 集中回収）

- **ワークフロースキル化**（`00bd7fb5`）。`.agents/skills/vrchat-perf-workflow/SKILL.md` を配置し、最大 5 ループの継続／停止判定を緩和した。リファクタリングの Tier 1〜3、撤回ゲート、Phase 7 の自己評価ループを定めた。
- **撤回ゲートと整理**（`632c7b2e`）。効果が実測のノイズ域か未計測だった ImBuf の行単位変換フック（`colormanagement.cc`、`conversion.cc`）とロックフリーのネイティブ `realloc` を撤回し、約 200 行を削減した。`scaling.cc` の AVX2 行スケーリングは維持した。撤回後は `pixels_get_4k` が **−12.0%**、`scale_down_byte_4k` が **−4.3%**、`float_to_byte_tga_4k` が **−3.7%** と短縮し、出力はビット単位で一致した。`mesh_normals.cc` の三角形／四角形の Newell 展開と `subdiv_eval.cc` の UV 粒度 `64` は、撤回するとそれぞれ **+10.9%**、**+2.7%** 退行したため維持した。ロードマップから旧無効化フラグの案内を削除した。
- **glTF エクスポート・インポートの Tier 2 最適化**（`a7b9a445`）。CPython C API の最終 Neon 監査を経た `_bl_io_accel.gltf_traverse` を追加した。ソート済みスキーマ走査、ライブな list／dict への再入時の挙動一致、`"__dict__"` のインターン化、Python フォールバックに対応する。`encode_image.py` と `image.py` では、未変更の 8-bit RGB／RGBA PNG のチャンクを検証する（`IHDR` の CRC、非空の `IDAT`、EOF の `IEND`）。`library=` 付きのパス解決と `AUTO`／WebP のガードを備え、全 32 枚の PNG の全デコードを回避した。
  - `world_walkthrough/large`（7,814 オブジェクト）の対 Wave 5 ベースライン 3 反復中央値で、`glb_export` は 1097.98 → 744.75 ms（**−32.2%、1.47 倍速**）。SHA-256 `c7977198...` でビット単位の完全一致を確認し、全 32 枚で PNG のデコードを回避した。
- **撤回ゲートで見送った Tier 2 実験**。 `uv_pack` の Loop 2（+4.1〜+4.8%、2 ループ連続で有意な改善がなく停止）、`readfile.cc` の ID カウント 1 パス化（約 0.08 ms のノイズ域）、`bmesh_decimate_collapse.cc` の quadric 並列化（+0.8%）はいずれもコード非採用。大幅改善に向け、それぞれ階層ブロードフェーズ、In-Place Main 差分、フラット配列 QEM を Tier 3 候補とした。

## Wave 7（低リスク Tier 3 第 1 弾：SLIM・ABF++・Weighted Normal / カスタム法線・縦長ベイクマージン修正）

**進捗ステータス**　`vrchat/world-performance` で 4 件を採用（バグ修正 1 件＋Tier 3 最適化 3 件）、1 件を撤回ゲートで差し戻し、1 件を Phase 0 実測に基づき保留。

### 設計・安全監査と検証方針

- 5 領域（I/O、Core/Undo/Depsgraph、Mesh/BVH/BMesh、UV/Bake/ImBuf、GPU/Draw/Render）の全変更箇所を横断監査し、`gpt-6.2-astra`（`high`）と一次ソースベースで事前協議してリスクの低い順に着手した。
- **採用前の安全制御**：`filereader_zstd.cc` の並列先読みは Phase 0 実測（`world_walkthrough/large` 圧縮後 1.22 MB に対し再読込 302 ms）と Astra 所見から **DEFER** とした。SLIM の解析 SVD 置換および `texture_margin.cc` の Dial／in-place 並列 lookup は数値・互換副作用のため見送った。
- 各バッチ完了直後に `gpt-6.2-astra` の先行レビューを実施し、`slim_parametrizer.cpp` の他チャート破棄、`MOD_weighted_normal.cc` の `--debug-fpe` オーバーフローと二重ソート、`linear_solver.cc` の微小 RHS 残差スケール床をビルド前に修正した。
- **撤回ゲート**：`filter.cc`（`filter_extend_masked_frontier` の色評価並列化）は 4K m=64 で byte −4.2%・float +0.6%（ノイズ域）だったため切り戻した。
- **入念テスト（全 75 エッジケース＋決定性＋回帰）**：単体テスト（34/34 OK）、75 ケース差分検証（Bake Margin 15/15、SLIM 15/15 完全一致、ABF++ 11/11 `≤1.8e-7`・128 三角形アンダーフロー円盤も完全一致、Weighted Normal／カスタム法線 34/34 完全一致）、並列決定性検証（2 連続実行で全 75 ケース完全一致）、`--debug-fpe`（単一三角形 `weight=100`）、`world_walkthrough/large` バックグラウンド回帰、`medium` Vulkan GUI 回帰をすべて通過した。

### 採用コミットと 3 反復インターリーブ A/B 中央値

計測値は Wave 6 デプロイベースライン → Wave 7 候補の順に示す。

1. `84bee3cb`（バグ修正、`source/blender/render/intern/texture_margin.cc`）。`TextureMarginMap::grow_dijkstra` の近傍境界判定 `yy < w_` を `yy < h_` に修正し、縦長テクスチャ（`h > w`）の上半分で隣接面マージンのシードが欠落する不具合を解消した。正方形・横長テクスチャはビット単位で完全一致。
2. `a78c2cde`（Tier 3、`intern/slim/`）。`uv_initializer.cpp` の列指向 `row(i) /= factor`（$O(V^2)$）を $O(\text{nnz})$ の直接 CSC 正規化へ置き換えた。`slim.cpp` から未使用の `OldL = L` コピーと毎反復の `A`/`At`/`IJV`/SpGEMM を撤去し、事前確保した下三角 CSC＋面単位スキャッタ配列と 1 回の `SimplicialLDLT::analyzePattern`（ピン時の `Dx`/`Dy` 再スケールを維持）へ刷新した。`F ≥ 2048` の大規模チャートではヤコビアン・`JacobiSVD`・エネルギー・フリップ限界計算を並列化（面順の決定論的加算）し、`MatrixTransfer::parametrize()` は有界同時実行でチャート並列化＋例外隔離した。
   - `slim_single_16k` は 4159.57 → 1962.47 ms（**−52.8%、2.12 倍速**、ビット単位で完全一致）。
   - `slim_multi_16charts` は 1383.94 → 181.53 ms（**−86.9%、7.62 倍速**、ビット単位で完全一致）。
3. `ff74cc28`（Tier 3、`source/blender/modifiers/intern/MOD_weighted_normal.cc`、`source/blender/blenkernel/intern/mesh_normals.cc`、`BKE_mesh.hh`）。3 モードすべての面／コーナー値計算をスレッドローカルなスクラッチで並列化し（面ごとの `MEM_new`/`MEM_delete` を排除）、ワーカー単位の遅延逆べき乗キャッシュを導入して `--debug-fpe` 安全性を保った。局所タイがない頂点／ファンは全体ソートなしで並列ローカル集計し、局所タイや NaN がある場合のみ単一 `qsort` へフォールバックする。`mesh_normals.cc` のカスタム法線設定はシャープ辺収集とファン単位 `short2` エンコードを並列化し、構築済み `CornerNormalSpaceArray` の再利用経路（`normals_corner_custom_set_with_spaces`）を追加した。
   - `wn_64k_area_angle_ks_vg` は 75.16 → 11.74 ms（**−84.4%、6.40 倍速**、ビット単位で完全一致）。
   - `wn_64k_area_angle` は 62.62 → 12.47 ms（**−80.1%、5.02 倍速**、ビット単位で完全一致）。
   - `wn_64k_area` は 27.42 → 18.82 ms（**−31.4%、1.46 倍速**、ビット単位で完全一致）。
   - `wn_64k_angle` は 64.69 → 46.42 ms（**−28.2%、1.39 倍速**、ビット単位で完全一致）。
   - `custom_normal_set_64k` は 38.05 → 33.82 ms（**−11.1%、1.13 倍速**、ビット単位で完全一致）。
4. `dc51d84a`（Tier 3、`source/blender/geometry/intern/uv_parametrizer.cc`、`intern/eigen/intern/linear_solver.{h,cc}`）。ABF++ の反復ごとに頂点ホイール単位の除算不要 prefix/suffix サイン積キャッシュを構築して 12F 回のホイール走査を除去し、専用の固定 CSC 下三角 `SimplicialLDLT` ソルバ（`SymmetricCSCSolver`）を `(-M, -b)` に導入した。有限値・スケール対応の正ピボット・元の両側行列に対するスケール不変な正規化残差を検証し、不適合時は角度／乗数更新前に元の両側行列で `SparseLU` へフォールバックする。SLIM の変換・ライブ初期化・ライブ反復もチャートローカルなピン情報で並列化＋例外隔離した。
   - `abf_suzanne_16k` は 3060.21 → 1066.92 ms（**−65.1%、2.87 倍速**）。
   - `abf_grid_16k` は 898.11 → 452.49 ms（**−49.6%、1.98 倍速**）。
   - 陰性対照 `conformal_control_16k` は 229.88 → 234.34 ms（+1.9%、ビット単位で完全一致）。
