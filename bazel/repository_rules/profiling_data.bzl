# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_5291aa4b730af3fa7f76c7d92e618d12e3c9ae53_aarch64_clang_thinlto_pgo_9.1.0-patch-6b24a491ead4c40008d6c1e9.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "e2d7a0e368a93bdff605aaf2ae10b5f4bb5a28ef0829544b19bf39521d5cbf18"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_5291aa4b730af3fa7f76c7d92e618d12e3c9ae53_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b24a491ead4c40008d6c1e9.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "4a109f7a42d572d628801272b35ec2d081993e086311272531d630ea60ec03cd"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_5291aa4b730af3fa7f76c7d92e618d12e3c9ae53_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b24a2c6fd5fe300077b42e2.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "3f1955807582276bc7c3d696939da06e9cc0492731e6e3a88fa907a769e0a555"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
