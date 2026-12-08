# Vendored third-party sources

## dropbear

Snapshot of `git@github.com:dmikushin/dropbear.git`, branch
`update-2026.94-cmake`, commit `60ff1311` (CMake port) on top of `bc613770`
(merge of upstream Dropbear 2026.94). Exported with `git archive`, so the
directory carries no `.git` of its own.

Update it by re-exporting a newer commit of that branch:

```
git -C <clone-of-the-fork> archive <commit> | tar -x -C third_party/dropbear
```
