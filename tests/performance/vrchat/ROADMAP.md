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
