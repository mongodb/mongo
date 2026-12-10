# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_69bdc96cd233c513ec66da18cf65e15598095be9_aarch64_clang_thinlto_pgo_9.1.0-patch-6b1aec0581e5780007e83ae2.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "e168d20a8932cab32e08e4bd95a2e82ac1056a5cdc842a722c5ae918713ff727"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_69bdc96cd233c513ec66da18cf65e15598095be9_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b1aec0581e5780007e83ae2.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "d0852fc1c5cf3bf21d2f19caf8fefe7bbd5476a60aac67ca8a893b68cd0e02ce"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_69bdc96cd233c513ec66da18cf65e15598095be9_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b1ae8e89f6ee800075222f9.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "d000d72ddf17fc24da75b3e329cc58804aa6f7e64064db19f25f4c03bd3b988c"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
