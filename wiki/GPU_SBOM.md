# GPU Software Bill Of Materials (SBOM)

> **This page is superseded.** The previous content was an imported 2023 wiki
> survey of third-party GPU-virtualization components. The complete,
> repository-scoped SBOM now lives at:

* **[`SBOM.md`](../SBOM.md)** - human-readable SBOM: primary component,
  first-party components, bundled third-party components with SHA-256 hashes,
  archived-documentation provenance, external build/run dependencies,
  dependency graph, license/redistribution terms, and the NTIA
  minimum-elements checklist.
* **[`sbom/open-iov-0.1.0.cdx.json`](../sbom/open-iov-0.1.0.cdx.json)**: 
  machine-readable CycloneDX 1.6 SBOM
  (serial `urn:uuid:e626c5a1-9697-4546-bb2b-5b4feb58e922`).

The SBOM covers every file tracked in this repository plus the external
components required to build, run and support it. NVIDIA drivers, GSP
firmware and CUDA packages are documented but **not distributed** here.
