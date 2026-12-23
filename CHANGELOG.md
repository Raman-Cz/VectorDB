# Changelog

## 0.1.0 (not released)

The first version. The formats of the files and of the interfaces can change in every version before 1.0.

- **Storage:** one folder with a log, sealed segment files and a manifest. Checksums cover all data. [docs/FORMAT.md](docs/FORMAT.md) describes every byte.
- **Rows:** `put`, `set`, `get`, `list`, `delete` by id or by filter. One request is stored completely or not at all.
- **Search:** vectors (cosine, dot product, L2), keywords (BM25), both together, and filters on metadata. Each answer says if it is complete and exact.
- **Vector index:** 8-bit codes with an exact second step, and a graph (HNSW) from 100,000 rows in a segment.
- **Changes while the database runs:** add and drop vector fields, add text and metadata fields, change the default vector field.
- **Deletes:** `purge` rewrites the files that hold deleted rows. It also runs by itself after 7 days.
- **Care:** `check`, `backup`, `salvage`, `export`, `import`, and a quality report that compares the graph with a full scan.
- **Interfaces:** an HTTP server for the local machine, a C library, a Python package and a command line. With `--dashboard`, the server shows a page about the database.
- **Systems:** macOS on ARM64. The build files for Linux were never run.
