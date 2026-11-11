# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_706bb85608c2378d1abc0a67342aa420441494e8_aarch64_clang_thinlto_pgo_9.0.8-patch-6aebf567771b42000707066e.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "1e076ab78d68c5087f410385d466dedaec0e43578791c970ad9e1c089e1b48ee"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_706bb85608c2378d1abc0a67342aa420441494e8_aarch64_clang_thinlto_pgo_bolt_9.0.8-patch-6aebf567771b42000707066e.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "a5633490f2b73d5d6865a561f6307f940972055bfdd67bbeda69cbb795a5f6f9"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_706bb85608c2378d1abc0a67342aa420441494e8_x86_64_clang_thinlto_pgo_bolt_9.0.8-patch-6aec18a0771b420007082d4b.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "6ced145813b09369813ec147801d614f44afc9c57f842f78b5285d7b59838fd4"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
