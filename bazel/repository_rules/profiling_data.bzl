# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_4e302bf0cee79c0a0216d3a5e6414b190d676d0f_aarch64_clang_thinlto_pgo_9.1.0-patch-6b19f999c2d8a800076154b9.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "d3317d6d8297852c54ecc87aaabfa1ad3b547399455966d06d6d539ce8fd467d"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_4e302bf0cee79c0a0216d3a5e6414b190d676d0f_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b19f999c2d8a800076154b9.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "e80c551d810db2d192d9fe6fdec26848183c4c8e46197f4785d906875c3cd8eb"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_4e302bf0cee79c0a0216d3a5e6414b190d676d0f_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b19fa005e52850007a6f92b.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "17f2e07e4f1a58eb84bb927b01a942bd29181c97b9073fe41033b54e744a7cd8"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
