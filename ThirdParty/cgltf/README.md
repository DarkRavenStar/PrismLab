# cgltf

| Item | Value |
|---|---|
| What | glTF 2.0 parser, one C header, no exceptions |
| Source | https://github.com/jkuhlmann/cgltf, tag `v1.15`, file `cgltf.h` and `LICENSE` |
| Commit of the tag | `360db1a95480fe102ae9c69b27c5d101167ff5ba` |
| Licence | MIT, [LICENSE](LICENSE) |
| Size | `cgltf.h` 203,857 bytes, with the local patches |
| SHA-256 `cgltf.h` | `42dd47a11a57a0948d237c6c9dfd738f700936ef49857a729bb7fe7030db3ed2`, with the local patches |
| Local changes | [sparse values are tightly packed](../patches/cgltf/0001-sparse-values-are-tightly-packed.patch), [characters of two escapes](../patches/cgltf/0002-characters-of-two-escapes.patch) |
| SHA-256 `LICENSE` | `f619925f80ef862497aaf8e8155ef218fa6a2190055129523ca3df9119a9ba95` |

Vendored as a header, not a submodule: one file, no build.
`Source/Render/GltfImport.cpp` is the only place that defines `CGLTF_IMPLEMENTATION`.
To update: download the new tag's two files, replace them, apply the patches again ([how](../patches/README.md)), update this table.
