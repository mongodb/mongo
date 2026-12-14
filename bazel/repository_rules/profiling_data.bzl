# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_01d89254e9c9b6ae1b6ad8779f0972de8821ba76_aarch64_clang_thinlto_pgo_9.1.0-patch-6b1cc0ace91bf100072621ac.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "06a2438912c54535f79d95f34dee139038a506ad9d56d67bd623965b3faf10c4"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_01d89254e9c9b6ae1b6ad8779f0972de8821ba76_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b1cc0ace91bf100072621ac.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "058d695ca530ead8fcbe81bd50ff6973a41db72df27c1e94e89d0da61f2174b3"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_01d89254e9c9b6ae1b6ad8779f0972de8821ba76_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b1cbea177c1bf00074abbb1.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "0a459429fa237bb49bc05954059290bfa86d060178618c71bb4e113a1884d0d7"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
