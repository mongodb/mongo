# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_5590fd60c4997cf72f82088dd786019bc2453eee_aarch64_clang_thinlto_pgo_9.1.0-patch-6b04fcb2a7313b000738f336.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "b95568a72cc9fcdec98580e7d0246c3a1a75953480ece32f71fe6c90d9f03b2a"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_5590fd60c4997cf72f82088dd786019bc2453eee_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b04fcb2a7313b000738f336.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "47aa9c670579e038f756feb6b46afd76ef3b2432a4d7cb81c5211775aa891442"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_5590fd60c4997cf72f82088dd786019bc2453eee_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b04fcc1971f080007ec8192.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "09ab62417b2504d290b870c55e651fd515739e76f0d11ec6f2a9dae934191d5f"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
