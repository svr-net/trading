# Third-party sources kept in the repository

The bridge image builds these from the copies here, never from their hosts. A host's outage can't break a build: netlib.org's did twice in December 2026. Each copy's checksum is checked when it's built (`docker/ibkr/Dockerfile.ibkr`).

| File | What | From | License | SHA-256 |
|---|---|---|---|---|
| `IntelRDFPMathLib20U2.tar.gz` | Intel's decimal floating-point library (libbid), which IBKR's C++ client is built with | https://www.netlib.org/misc/intel/IntelRDFPMathLib20U2.tar.gz | Intel's BSD-style license (in the archive) | `93c0c78e0989df88f8540bf38d6743734804cef1e40706fd8fe5c6a03f79e173` |
| `protobuf-cpp-3.12.4.tar.gz` | Protocol Buffers 3.12.4 (IBKR's generated code needs exactly 3.12) | https://github.com/protocolbuffers/protobuf/releases/download/v3.12.4/protobuf-cpp-3.12.4.tar.gz | BSD-3-Clause (in the archive) | `ccfbaaba52f67e0e6536a05f3df3f6618620d255513cfca3a07f5935b624e26b` |

To change a version, replace the file, update its checksum here and in the Dockerfile, and the next build rebuilds only that layer.
