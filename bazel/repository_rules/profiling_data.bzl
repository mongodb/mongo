# This file gets automatically updated by profile_data_pr.py. Do not change the path to this file or variables in this file
# without updating that script.
DEFAULT_CLANG_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_079de4287003cb7216085a3ee38dee99203ca6ef_aarch64_clang_thinlto_pgo_9.0.9-patch-6af530d71d2579000784ab8a.profdata"
DEFAULT_CLANG_PGO_DATA_CHECKSUM = "d14a2816b3ee9c656171ec2095464538952b10325644d5da54f2ab615b44fd36"

DEFAULT_GCC_PGO_DATA_URL = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/pgo/mongod_efcbfdbb937f52078925254ed32fbca7901b4ae6_aarch64_gcc_lto_pgo_8.3.0-alpha0-1055-gefcbfdb-patch-68bfb348576a720007510f50.tgz"
DEFAULT_GCC_PGO_DATA_CHECKSUM = "29b9d919abdccb4a2eeb38670e0489312792700559eb7282e0b02fe2f5ec7744"

# BOLT profiles are tied to the binary layout of each architecture and can never be shared,
# so there is one entry per architecture. PGO profiles above are IR-level and source-keyed,
# so both architectures intentionally share the arm64-trained PGO data.
DEFAULT_BOLT_DATA_URL_ARM64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_079de4287003cb7216085a3ee38dee99203ca6ef_aarch64_clang_thinlto_pgo_bolt_9.0.9-patch-6af530d71d2579000784ab8a.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_ARM64 = "6638c7b34d92ee26d5c4012f7d49f1a76d566d2e4a947ab816ab60cd65b14cd4"

DEFAULT_BOLT_DATA_URL_X86_64 = "https://mdb-build-public.s3.us-east-1.amazonaws.com/profiling_data/bolt/mongod_079de4287003cb7216085a3ee38dee99203ca6ef_x86_64_clang_thinlto_pgo_bolt_9.0.9-patch-6af52d091d25790007849d18.fdata"
DEFAULT_BOLT_DATA_CHECKSUM_X86_64 = "04cacd7378bf554120921c5c6d41b235428928af1c41f002c9e51262c9448f20"

# CSPGO is a pre-merged profdata combining stage-1 PGO data with stage-2 context-sensitive
# data. Populate these once a profile has been generated and uploaded. This is currently
# unused as it does not show significant performance improvements.
DEFAULT_CLANG_CSPGO_DATA_URL = ""
DEFAULT_CLANG_CSPGO_DATA_CHECKSUM = ""
