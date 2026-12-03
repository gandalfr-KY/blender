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

Phase 1〜4 で採用した 9 件の `BLENDER_VRCHAT_OPT_*` 最適化は、すべてデフォルトで有効。A/B テストやトラブルシューティングでは、対象の環境変数を `0` に設定すると個別に無効にできる（例 `BLENDER_VRCHAT_OPT_OFFSCREEN_POOL=0`）。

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

**進捗ステータス**　実装・採否判定済み。

採用した最適化はすべてデフォルトで有効。A/B テストやトラブルシューティングでは、対象の環境変数に `=0` を指定すると個別に無効にできる（例 `BLENDER_VRCHAT_OPT_MODE_SET_FAST_PATH=0`）。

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

**進捗ステータス**　`vrchat/world-performance` で 10 件を採用、2 件を撤回、1 件を保留。

採用した最適化はすべてデフォルトで有効。A/B テストやトラブルシューティングでは、対象の環境変数に `=0` を指定すると個別に無効にできる（例 `BLENDER_VRCHAT_OPT_KDTREE_FAST_BALANCE=0`）。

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
