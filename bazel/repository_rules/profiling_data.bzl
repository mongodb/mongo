# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_fc882267b5b6c7a5c125101da7ed8678e81a721e_aarch64_clang_thinlto_pgo_9.1.0-patch-6b08f115acb1450007aef00a.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "5949361f59bff196185506d98f3fe160f0d957f9e84a5ca3c18f6fefdf3d72e4"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_fc882267b5b6c7a5c125101da7ed8678e81a721e_aarch64_clang_thinlto_pgo_bolt_9.1.0-patch-6b08f115acb1450007aef00a.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "3b7fcb1890254418c011686017322a52fb3e8b28b6d049d8e761c35ee602fe20"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_fc882267b5b6c7a5c125101da7ed8678e81a721e_x86_64_clang_thinlto_pgo_bolt_9.1.0-patch-6b08f264458c1f000737cff3.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "12df7c6aa6b6db3fba8d1d0b22acad277406d3f091923d137427a0e664ad5d08"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
