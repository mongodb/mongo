# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_4d02cc49001eae1b8bbb77a6d283b882d3b64f46_aarch64_clang_thinlto_pgo_9.1.0-patch-6b122b0abe54c00007a58493.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "242ec476d422df81f9c2b1b20f6d0ec485fd5e299671d6ed55c351e51f92b3a8"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_4d02cc49001eae1b8bbb77a6d283b882d3b64f46_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b122b0abe54c00007a58493.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "f541de17c62f651d86e6ff6cd74b0ac9c315c020246d737c79a5db3cbbecd690"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_4d02cc49001eae1b8bbb77a6d283b882d3b64f46_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b122baedb9c4200074a0179.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "689eab4be317ec41f6cfc2d09628424a4950cf31abc1f18b89a4a22807a5dbdd"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
