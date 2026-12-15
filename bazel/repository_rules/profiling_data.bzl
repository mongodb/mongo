# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_1e0f2d2107521d86f7a86bf40df2b8cdf16a5458_aarch64_clang_thinlto_pgo_9.1.0-patch-6b20b050299dc50008f68c27.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "3a867f5225f96d55a30088ba974d1c9d6b86f22e40a66f180bf1bd5df591baeb"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_1e0f2d2107521d86f7a86bf40df2b8cdf16a5458_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b20b050299dc50008f68c27.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "a0309b42d4385e9ac9c549de8208494fe5bf65169ad74874d18136b6e0328256"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_1e0f2d2107521d86f7a86bf40df2b8cdf16a5458_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b20aec56a62ad0007e1cc71.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "9adb6488c16eb282c8d256b7f174f0604a1d646d8d5de2255e3a5dd9d7223788"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
