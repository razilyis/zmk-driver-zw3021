# 作業履歴

## 2026-12-25 未コミット変更を最新mainへ統合

- 目的: Devの未コミット変更を、リモートDev統合済みのmain（310e953）へ取り込む。
- 実施内容: 元変更をstashに保存し、7ファイルの競合を解消。最新mainの登録結果・読み取り進捗・照合表示と出力編集の排他制御を維持。
- 統合機能: BLEの接続準備状態判定、通知成功後のリング消費と接続世代管理、5枠一括取得、送信完了後の応答タイムアウト、切断時の送信キャンセル、キーイベント間隔35ms、INT再待機上限500ms。
- busy制御: 最新mainのspinlockを用いて管理要求・指紋照合・出力編集を排他制御。成功した変更は取得済み登録マップへ反映し、処理中・失敗後は無効として扱う。
- 影響範囲: README.md / README.ja.md / docs/index.html / include/zw3021.h / src/ble_rpc.c / src/rpc_commands.c / src/zw3021.c と本履歴。
- ZMK設定: .conf / .overlay / .dtsi / .keymap / west.yml / GitHub Actionsは変更なし。レイヤー番号・board/shield・GPIO配置の変更なし。センサー搭載側（splitならPeripheral）のキー送信とBLE RPCに影響。Centralの設定変更なし。
- メモリ: BLE RPC処理スタック2560バイト（変更なし）、送信リング512→1024バイト。Kconfig値・ACLバッファ・接続数・ペアリング・central proxy設定は変更なし。Studio/Prospector専用設定の変更なし。RAM使用量は増加し、ターゲットのリンク後サイズ・消費電力は未測定。
- 確認: git diff --check、Web UI全体のJS構文、USB/BLEタイムアウト開始時点、早い応答、切断キャンセル、分割UTF-8、BLE準備待ち、旧セッション応答の無視、一括取得・旧FWフォールバックをホスト検証。
- 確認: 実RPCコードとドライバの要求受付・状態取得関数をホストclangでコンパイルし、ASan/UBSan付きで最大長応答・非公開出力・操作受付番号・照合/編集/管理排他・番号周回・登録マップ有効性を検証。Zephyr全体のビルドと実機確認は未実施。
- 検証修正: ホスト検証の登録要求にconfirm_replaceを追加（テスト入力の不足）。製品の確認要件は維持。
- Torabo-chan比較: 最新成功Actions（51482836494、Dev fb95d4f）はdriver 310e953にscripts/torabo-ble.patchを適用。アクティブHIDホストへの応答・接続間隔維持という専用処理は今回の統合に含めていない。同一のビルド内容にはならない。Torabo-chanリポジトリは変更なし。
- 次の候補: 利用するboard/shieldでファームウェアビルド・実機確認。Torabo-chanに採用する場合は専用BLEパッチとの整合を別途確認。

## 2026-12-25 Torabo-chan のHID接続を利用するBLE RPC

- fb95d4f の専用パッチを現行の送信キューに移植。CONFIG_ZW3021_BLE_RPC_ACTIVE_PROFILE で有効化し、標準の独立接続は維持。
- 要求受付と通知時に暗号化とアクティブプロファイルを確認。広告の再開とRPC切断を別々に管理。HID接続間隔は変更しない。
- 対象は seeeduino_xiao_ble / torabo_chan torabo_zw3021。接続数、ACL、スタック、レイヤー変更なし。

## 2026-12-25 出力先変更とRPC失敗時の処理

- 照合開始以降に出力先が変わった場合は後続キーを中止。HID共有時はプロファイル変更で旧RPC接続を解放し、要求・応答ともに接続世代を確認。
- 一括・個別読み取りで保存領域の異常を通知。設定画面は保存失敗後に再取得し、送信待ちを含む20秒の期限を設定。
- Torabo-chanでHID共有・独立BLEの両方をローカルビルド。ホストで保存中断、タイムアウト、読み取りエラーを検証。実機未確認。
