# cgltf

| Item | Value |
|---|---|
| What | glTF 2.0 parser, one C header, no exceptions |
| Source | https://github.com/jkuhlmann/cgltf, tag `v1.15`, file `cgltf.h` and `LICENSE` |
| Commit of the tag | `360db1a95480fe102ae9c69b27c5d101167ff5ba` |
| Licence | MIT, [LICENSE](LICENSE) |
| Size | `cgltf.h` 203,037 bytes, with the local patch |
| SHA-256 `cgltf.h` | `5d13f68cdf882a5c2c0a6bd033490addc9cefe7829d331ba3ef2acc4ef530757`, with the local patch |
| Local change | [sparse values are tightly packed](../patches/cgltf/0001-sparse-values-are-tightly-packed.patch) |
| SHA-256 `LICENSE` | `f619925f80ef862497aaf8e8155ef218fa6a2190055129523ca3df9119a9ba95` |

Vendored as a header, not a submodule: one file, no build.
`Source/Render/GltfImport.cpp` is the only place that defines `CGLTF_IMPLEMENTATION`.
To update: download the new tag's two files, replace them, apply the patch again ([how](../patches/README.md)), update this table.
