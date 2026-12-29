# cemruntest1

Windows builds of Cemu with the Smash 4 patches in `cemu/patches/` (see `cemu/README.md`).

The workflow `.github/workflows/cemu-smash4.yml` applies every `cemu/patches/0*.patch` in order to Cemu at the pinned
commit, builds it, and publishes `cemu-smash4-NNNN.zip` and `cemu-smash4-friend-kit-NNNN.zip` (NNNN = the newest patch)
as artifacts, or as a prerelease when the artifact storage is full. It runs on every push that changes the patches, or by
hand from the Actions tab.
