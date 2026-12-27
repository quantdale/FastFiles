# FastFiles dogfood tools

These commands create and manage disposable local fixtures outside the repository.
All fixture output stays outside the repository; the scripts refuse repository-local
output paths.

## Fixture

```powershell
pwsh ./verify/dogfood/New-DogfoodFixture.ps1 -Root "$env:TEMP/FastFiles-dogfood" -Profile Small
pwsh ./verify/dogfood/Compare-DogfoodFixture.ps1 `
  -ExpectedManifest "$env:TEMP/FastFiles-dogfood/fixture-manifest.jsonl" `
  -ActualRoot "$env:TEMP/FastFiles-dogfood"
pwsh ./verify/dogfood/Reset-DogfoodFixture.ps1 -Root "$env:TEMP/FastFiles-dogfood"
```

The generator is deterministic and the reset command requires its marker file.
The compare command independently checks paths, type, and size by default; add
`-HashFiles` for a stronger content check on small fixtures. Use the snapshot and
compare commands to verify filesystem truth after manual file-operation checks.
