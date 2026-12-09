# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_76639f8cccac9124d9d9aeff2bc04bba873d368f_aarch64_clang_thinlto_pgo_9.1.0-patch-6b18c5f3616e190007eea0dc.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "b20a0635fcc2c1ca6170c93292c60fe80fe9bb43ab1783db6d58a42cb639e304"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_76639f8cccac9124d9d9aeff2bc04bba873d368f_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b18c5f3616e190007eea0dc.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "23e647c37f15dd73a6df93354d9b16ac68b4df34aab0b08ffcbffc11331bad19"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_76639f8cccac9124d9d9aeff2bc04bba873d368f_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b18c5f11f953400077c84cf.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "38592107bf8261f3fe174413d4da827d0123f87f89023e6f1d22a83cc593f8d2"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
