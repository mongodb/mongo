# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_260d2adc8f0bb6f25795a1e071be949d52ec5eb4_aarch64_clang_thinlto_pgo_9.0.5-patch-6ad80518e6a61300075aee6f.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "4c680833c9e7678ac340e3df9a6278a45c75088690c3baae342c5f5808e4f7f8"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_260d2adc8f0bb6f25795a1e071be949d52ec5eb4_aarch64_clang_thinlto_pgo_bolt_9.0.5-patch-6ad80518e6a61300075aee6f.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "147d88a63f5b46288f5a02aa50cb656e8ddd39a00ecff3082af6895530434c03"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_260d2adc8f0bb6f25795a1e071be949d52ec5eb4_x86_64_clang_thinlto_pgo_bolt_9.0.5-patch-6ad8002b0c39260007a9daa6.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "60d12109f4b0783c4e5a838e441918da823446032d1e19ba62433a42cda5cc93"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
