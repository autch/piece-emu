# CI とリリース

GitHub Actions の構成と、リリースの手順。libretro コアの各プラットフォーム向けバイナリは libretro 公式の buildbot（`.gitlab-ci.yml`）が作るので、ここでは扱わない。

| ワークフロー | 起動 | 内容 |
|---|---|---|
| `ci.yml` | `main` への push、PR、手動 | Linux と Windows でビルドし、ユニットテストを実行 |
| `release.yml` | `v` + 数字で始まるタグの push | Windows x64 版の zip を作り、**下書き**のリリースに添付 |
| `build-windows.yml` | 上の 2 つから呼ばれる | Windows のビルド、テスト、zip の作成と検査 |

ベアメタルテストは LLVM ツールチェーンが必要なので、CI では実行しない。

## リリース手順

```sh
git tag v20260516 && git push origin v20260516
```

1. `release.yml` が終わると、Releases に下書き（pre-release）ができる。
2. zip を手元の Windows で確認し、リリースノートを書いて公開する。公開するまで利用者には見えない。

失敗したら、下書きが残っていれば削除してから、ワークフローを再実行する。タグを打つ前に試すには、`ci.yml` の実行結果にある `windows-x64`（同じ手順で作った zip、14 日間保存）を使う。

利用者は、zip がこのリポジトリのワークフローで作られたことを確認できる。

```sh
gh attestation verify piece-emu-system_20260516.zip -R autch/piece-emu
```

## Windows 版の zip

- 中身の一覧は `.github/scripts/package-windows.ps1` にある。
- C/C++ ランタイムは静的リンク（`.github/vcpkg-triplets/x64-windows-dist.cmake`）なので、VC++ 再頒布可能パッケージは不要。SDL3 と libusb（LGPL）は DLL のまま同梱する。`check-windows-package.ps1` が、ランタイムへの依存がないことと、各 exe が起動することを確かめる。

## アクションと vcpkg の更新

- 使うアクションは `.github/workflows/actions.lock` がコミット単位で固定する。更新は Dependabot が PR を作り、ロックファイルも同時に直す。
- `uses:` を手で変えたら、`gh actions-lock`（`gh extension install github/gh-actions-lock`）を実行してロックファイルも一緒にコミットする。ロックファイルは手で編集しない。
- vcpkg は `build-windows.yml` の `ref:` でコミットを固定している。Dependabot の対象外なので、SDL3 などを上げたいときに手で更新する。

## セキュリティ上の方針

GitHub の [Secure use reference](https://docs.github.com/en/actions/reference/security/secure-use) に従う。

- 権限は既定でなし。書き込みは下書きを作るジョブだけに与え、そのジョブではリポジトリのコードを実行しない。
- PR は `pull_request` で動かし、`pull_request_target` は使わない。
- タグ名などの外部の値は、`run:` に直接埋め込まず環境変数で渡す。
- リリースのビルドではキャッシュを使わない。キャッシュの内容は署名も検証もされないため。
