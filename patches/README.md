# Changes against WinMac 1.3-6

[render.patch](render.patch) compares the bridge in **Silvex 1.2.3** with [the source in this repository](../bridge-src/). It changes seven existing files and adds fifteen headers. It includes the work leading up to V20. For the five changes since V19, see [the rendering notes](../docs/RENDERING.md).

To see the affected files without applying the patch, run this from the repository root.

```sh
git apply --stat patches/render.patch
```

The paths in the diff are relative to the upstream WinMac source tree. In [manifest.json](manifest.json), `original` records the upstream files, `sources` records the V20 revisions and `null` identifies files added here.

The app already contains the compiled changes. Leave your installed WinMac and game folders as they are.
