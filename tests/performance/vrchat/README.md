# VRChat ワールド制作ベンチマーク

Blender 5.2.5 LTS を対象に、VRChat 向けの小物制作、室内編集、ワールド内の視点移動を計測する。想定環境は Windows 11 x64、Ryzen 5 5600、RAM 32 GB、GeForce RTX 3050（VRAM 8 GiB）。ホスト側は Python 3.10 以上の標準ライブラリで動作する。

最適化の方針とフェーズ別の進捗は [ロードマップ](ROADMAP.md)、実装バッチと安全条件は [最適化設計書](DESIGN_BLUEPRINT.md) を参照。

## シーンとケース

| シーン | 内容 | 視点数 |
| --- | --- | ---: |
| `prop_single` | テーブルと照明。Bevel、Array、Subdivision Surface、UV 付きの部品 | 6 |
| `room_interior` | 床、壁、天井、窓、照明。リンク複製とコレクションインスタンスの家具 | 6 |
| `world_walkthrough` | 広場、廊下、部屋をつないだゾーン。入れ子のコレクションと多数のインスタンス | 8 |

`small`、`medium`、`large` はオブジェクト数、テクスチャ枚数と解像度、ワールドのゾーン数を段階的に増やす。EditMesh 用には別のグリッドを生成し、面数を 256、4,096、36,864 と増やす。全スケールで頂点 0 と面 0 を編集する。対象要素の検索は計測区間の外で行い、`update_edit_mesh` は独立して計測する。既存の fixture は再生成する。テクスチャは固定シードから生成し、各 `.blend` の隣の `textures/` に置く。

| ケース | 計測する操作 |
| --- | --- |
| `render_multiview` | 視点ごとの描画、PNG 保存、頂点 1 個の編集後の再描画 |
| `scene_ops_mcp` | トランスフォームと依存グラフ更新、親子付け、リンク複製とコレクション操作、RNA 名検索、Undo Push |
| `mesh_edit_undo` | 頂点移動、面 1 枚の押し出し、頂点マージ、メッシュ更新、Undo／Redo、モディファイア再評価 |
| `uv_bake` | LSCM／ABF、`merge_overlap` の有無、Cycles の AO と拡散照明ベイク |
| `io_textures` | 圧縮 Blend の保存・再読込、Unity 座標軸の FBX と GLB の往復、画像のデコードと GPU バインド |
| `vram_budget` | `--vram-stress` で追加する GPU テクスチャ割り当てと常駐サンプリング |

### 描画パス

| パス | 計測対象 |
| --- | --- |
| `camera_render` | Workbench、EEVEE、Cycles のカメラレンダーと PNG 保存 |
| `offscreen_look_per_capture` | GUI で BlenderMCP の `look` と同様に、毎回 `GPUOffScreen` を作成し、リージョン行列で描画して `texture_color` を読み戻す。オフスクリーンを解放してから Blender Image で PNG を保存する |
| `offscreen_reused` | GUI で同じ描画・読戻し・保存を行い、`GPUOffScreen` をケース終了まで再利用する |

オフスクリーンでは Workbench をソリッド表示、EEVEE をレンダー表示で計測する。Cycles は `camera_render` で計測する。`cold` は視点 0 の初回、`first_visit` は残りの視点の初回、`warm` は全視点を一度描画した後の再訪を指す。`--repeats` 回の再訪を行い、各フレームの視点番号と所要時間を記録する。頂点編集の直前と直後に視点 0 を描画し、`warm_edit_control` と `post_edit` の差を記録する。

カメラレンダーの warm は同一プロセス内での反復を指す。EEVEE と Workbench は `RE_USE_GPU_CONTEXT` を使うため、`use_persistent_data` を設定してもエンジンのレンダーデータはレンダー間で永続化されない。Cycles の既定デバイスは CPU。`--cycles-device cuda` または `optix` で NVIDIA デバイスを選べる。対応ビルドでは `--gpu-backend opengl` または `vulkan` で表示バックエンドを選べる。Windows 版 Blender 4.3 の CPU ベイクはクラッシュ回避のため 1 スレッドで実行する。

### ファイル往復とテクスチャ

Blend はシーンと参照インスタンスのマニフェストを保存前と再読込後で照合する。FBX と GLB は評価済みメッシュとコレクションインスタンスを明示的なオブジェクト階層に展開し、同じ入力から書き出して再取込する。オブジェクト数、親子関係、ワールド変換、頂点・辺・面の数、法線、UV、マテリアル名と面への割り当て、参照画像名を検証する。FBX と GLB は UV シームでの頂点分割や三角形化を共通化するため、位置で統合した頂点・辺と三角形の数で照合する。コーナー法線は各成分の絶対誤差 0.002 を許容する。FBX と GLB の再取込後は、マテリアルが参照する画像の寸法と、Blender がデコードした `image.pixels` の float32 リトルエンディアン SHA-256 を書き出し前の画像と照合する。

FBX はネイティブの `wm.fbx_import` を優先し、旧バージョンでは `import_scene.fbx` に切り替える。実際に使用した FBX と glTF の取込・書出オペレーター ID は結果の `metadata` に記録する。往復検証が終わった `.blend`、`.fbx`、`.glb` は削除する。`--keep-artifacts` で保持できる。レンダーとベイクの比較用 PNG、JSON、ログは結果ディレクトリに残る。

## 実行例

リポジトリルートから実行する PowerShell の例。Blender 実行ファイルのパスを使用するビルドに置き換える。

~~~powershell
$bench = 'tests/performance/vrchat'
$blender = 'C:/path/to/blender.exe'

python "$bench/run_benchmarks.py" list
python "$bench/run_benchmarks.py" generate-scenes --blender $blender --scale small
python "$bench/run_benchmarks.py" run --blender $blender --scale small --dry-run

python "$bench/run_benchmarks.py" run --blender $blender --label viewport --mode gui `
  --scenes room_interior --cases render_multiview --engines workbench eevee `
  --render-paths offscreen_look_per_capture offscreen_reused --repeats 3
~~~

`background` は `--background --factory-startup` で起動する。`gui` は 3D ビューポートの初期化を待ってタイマーでケースを実行する。各子プロセスに専用の一時ディレクトリを作成し、`TEMP`、`TMP`、`TMPDIR` と Blender のユーザー設定、キャッシュ、データファイル、スクリプト、拡張機能の場所を分離する。GUI の `quit.blend` はそのディレクトリに保存される。終了、起動失敗、タイムアウトのいずれでも親プロセスが一時ディレクトリを削除し、結果に一時パスと削除の成否を記録する。`BLENDER_SYSTEM_SCRIPTS` は起動元の設定を引き継ぐ。

`generate-scenes` に `--out-dir` を指定した場合は、実行時の `--scene-dir` に同じ場所を渡す。スケールごとにディレクトリを分ける。`--timeout` はケースごとの制限時間（秒）、`--poll-interval` はサンプリング間隔（秒）。実行前に出力先と一時ディレクトリの空き容量を確認し、`--min-free-mib`（既定 512 MiB）を下回る場合はエラーを記録して残りのケースを中止する。対応するバックグラウンドビルドでは `gpu.init()` でテクスチャ操作の可否を確認する。

## A/B 比較と採用基準

比較では実際に使用した `.blend` とテクスチャ一式の SHA-256、シーン、スケール、結果スキーマ、実際の GPU バックエンド、実行モードと設定、計測フェーズの集合を照合する。`--env KEY=VALUE` は複数指定できる。

~~~powershell
python "$bench/run_benchmarks.py" run --blender $blender --label baseline `
  --scenes room_interior --cases render_multiview --engines eevee `
  --repeats 5 --env MY_BLENDER_OPT=0
python "$bench/run_benchmarks.py" run --blender $blender --label candidate `
  --scenes room_interior --cases render_multiview --engines eevee `
  --repeats 5 --env MY_BLENDER_OPT=1

$baseline = (Get-ChildItem "$bench/output/runs/*_baseline" | Sort-Object Name | Select-Object -Last 1).FullName
$candidate = (Get-ChildItem "$bench/output/runs/*_candidate" | Sort-Object Name | Select-Object -Last 1).FullName
python "$bench/run_benchmarks.py" compare "$baseline/result.json" "$candidate/result.json" `
  --md "$candidate/comparison.md" --json "$candidate/comparison.json"
~~~

複数フェーズのケースでは、主指標に含まれる各フェーズの中央値を足す。独立実行を追加するには `--baseline-run` と `--candidate-run` を繰り返し指定する。独立実行間では中央値と IQR を比較する。

| ケース | 採用判定の主指標 |
| --- | --- |
| `render_multiview` | 再訪フレームの中央値 |
| `scene_ops_mcp` | オブジェクト操作、名前検索、Undo Push |
| `mesh_edit_undo` | Undo、Redo、モディファイア再評価 |
| `uv_bake` | AO と拡散照明のベイク |
| `io_textures` | Blend・FBX・GLB の往復とテクスチャのロード・バインド |
| `vram_budget` | テクスチャ割り当て |

上記の時間指標に加えて、定常 RSS と PID 別の定常専用 VRAM を採用判定の主指標とする。主指標が 5% 以上改善し、同等性とメモリの基準を満たせば `ADOPT (>=5%)` とする。IQR が採用境界をまたぐ場合は `HOLD_VARIABILITY` とする。初回描画や編集前後のフレーム、個別フェーズは診断用に残す。5% 以上のメモリ悪化は `REGRESSION`、主指標の改善も伴う場合は `TRADEOFF` とする。基準が 0 のメモリ増加は絶対量で表示し、32 MiB 以上を悪化とする。

GPU 負荷がある計測フェーズの自動採用には、比較可能な PID 別 VRAM サンプルが必要となる。サンプルが欠ける場合は、速度を表示して `NO_VRAM_EVIDENCE` とし、自動採用を保留する。対象は GPU レンダーの再訪、GPU ベイク、テクスチャの常駐区間、VRAM ストレス試験の常駐区間。Cycles の実行デバイスは `metadata.effective_cycles_device` に記録する。CPU のみのカメラレンダーとベイクは採用時の VRAM 要件から外れる。フェーズの不一致は `INCOMPLETE`、主指標を比較できない行は `NO_DATA` とする。実行または比較が全件スキップまたは空なら `NO_COVERAGE` と終了コード 2 を返す。`--allow-skipped` でこの状態の終了コードを 0 にできる。

PNG の比較は PSNR 40 dB 以上、SSIM 0.995 以上、最大バイト差 8 以下を既定とする。SSIM は各チャンネルで画像全体を一つの窓として計算し、チャンネル間で平均する。画素が同じ場合の PSNR は JSON で `null` とする。チャンク順序と展開サイズを検証し、`tRNS` や異なる `gAMA`、`cHRM`、`sRGB`、`iCCP` を含む画像は同等と判定しない。`--bit-exact` は PNG のファイルバイト一致を要求する。`--psnr-db`、`--ssim`、`--max-abs-diff`、`--numeric-rel`、`--numeric-abs` で許容値を指定できる。

## RAM と VRAM

- Windows は Working Set（RSS）、Peak Working Set、Private Usage（private bytes）を MiB で記録する。Blender 内部では初期処理後のループ開始前、各反復の後処理後、終了前の約 300 ms の静止区間で測る。最後の終了前サンプルを定常メモリとして使う。Linux は `/proc` が利用できる場合に RSS を記録する。
- Windows WDDM では PDH の `GPU Process Memory` から対象 PID の Dedicated Usage と Shared Usage を取得し、アダプターの LUID をまたいで合計する。採用判定用の比較では、両方の実行で比較できる `wddm_pdh_dedicated`、`nvidia_smi_pid` の順で選ぶ。Shared Usage のピーク値と定常値はフェーズごとに比較し、アダプター全体の `gpu_wide_delta` と `min_headroom_mb` とともにメモリ悪化の判定に使う。
- `nvidia-smi` のアダプター別使用量と容量から起動前との差と最小空き容量 `min_headroom_mb` を計算する。アダプター全体の値には他プロセスの使用量も含まれる。各クエリには独立した開始・終了時刻を付ける。計測区間と重なるクエリの有効サンプル数、ピーク、末尾最大 5 件の中央値を記録する。短い処理のピークはサンプリング間隔に依存する。
- `--vram-stress` は NVIDIA アダプターが 1 台の環境で、起動前の空き容量より約 128 MiB 多くなるまで 4,096 × 4,096 の RGBA8 テクスチャを 64 MiB 刻みで割り当てる。要求総量は最大 8 GiB。テクスチャはメモリ上で生成する。常駐時の `min_headroom_mb`、割り当て量、失敗、PDH Shared Usage の増分を記録する。Shared Usage の増分はシステムメモリ使用の指標で、個別リソースの退避の確定には使えない。

## 出力とテスト

既定の出力先は `output/scenes/` と `output/runs/`。比較に使う `result.json` と PNG の相対配置を保つ。

~~~powershell
python -m unittest discover -s tests/performance/vrchat/tests -v
python -m compileall -q tests/performance/vrchat
~~~
