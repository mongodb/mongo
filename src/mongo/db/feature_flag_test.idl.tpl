#import bisect
#import re
#import yaml
##
#from packaging.version import Version
##
#set $releases_yml_path = $args[0] ## The path to a `releases.yml` file.
#set $mongo_version = $args[1]     ## The value of MONGO_VERSION.
##
#set $releases_file = open($releases_yml_path, 'r')
#set $releases = yaml.safe_load($releases_file)
#set $lts_releases = list(map(Version, $releases['longTermSupportReleases']))
##
## Parse the "MAJOR.MINOR" version from mongo_version.
#set $latest = Version(re.match(r'^[0-9]+\.[0-9]+', $mongo_version).group(0))
##
## The most recent lts release prior to 'latest'.
#set $last_lts = lts_releases[bisect.bisect_left(lts_releases, latest) - 1]
##
global:
  mod_visibility: public
  cpp_namespace: "mongo::feature_flags"
  cpp_includes:
  - "mongo/db/change_streams_cluster_parameter.h"

imports:
    - "mongo/db/basic_types.idl"
    - "mongo/db/topology/cluster_parameters/cluster_server_parameter.idl"

structs:
    CWSPIntStorage:
      description: "Storage used for cwspTestNeedsLatestFCV"
      inline_chained_structs: true
      chained_structs:
          ClusterServerParameter: ClusterServerParameter
      fields:
          intData:
              type: safeInt64
              default: 0

feature_flags:
    featureFlagToaster:
      description: "Create a feature flag"
      cpp_varname: gFeatureFlagToaster
      default: false
      fcv_gated: true

    featureFlagFryer:
      description: "Create a feature flag"
      cpp_varname: gFeatureFlagFryer
      default: false
      fcv_gated: true
    
    featureFlagFork:
      description: "Create a feature flag that should not be FCV gated"
      cpp_varname: gFeatureFlagFork
      default: true
      fcv_gated: false

#def $ver_str(v): ${'{}.{}'.format(v.major, v.minor)}
    featureFlagBlender:
      description: "Create a feature flag"
      cpp_varname: gFeatureFlagBlender
      default: true
      # The version should be a valid FCV not equal to GenericFCV::kLastLTS in
      # the generated 'releases.h' file.
      version: $ver_str(latest)
      fcv_gated: true

    featureFlagSpoon:
      description: "Create a feature flag"
      cpp_varname: gFeatureFlagSpoon
      default: true
      # The version should match GenericFCV::kLastLTS in the generated 'releases.h' file.
      version: $ver_str(last_lts)
      fcv_gated: true

    featureFlagOperationFCVOnly:
      description: "A feature flag that can be checked against an Operation FCV only"
      cpp_varname: gFeatureFlagOperationFCVOnly
      default: true
      version: $ver_str(latest)
      fcv_gated: true
      check_against_fcv: operation_fcv_only

    featureFlagInDevelopmentForTest:
      description: "Incremental feature rollout flag"
      cpp_varname: gFeatureFlagInDevelopmentForTest
      incremental_rollout_phase: in_development
      fcv_gated: false

    featureFlagRolloutForTest:
      description: "Incremental feature rollout flag in the 'rollout' phase"
      cpp_varname: gFeatureFlagRolloutForTest
      incremental_rollout_phase: rollout
      fcv_gated: false

    featureFlagReleaseForTest:
      description: "Incremental feature rollout flag in the 'release' phase"
      cpp_varname: gFeatureFlagReleaseForTest
      incremental_rollout_phase: release
      fcv_gated: false

    featureFlagSerializeForTest:
      description: "IFR flag with serialize_for_fcv for testing"
      cpp_varname: gFeatureFlagSerializeForTest
      incremental_rollout_phase: in_development
      fcv_gated: false
      serialize_on_outgoing_requests: true
      version: $ver_str(latest)

    featureFlagTestIFR:
      description: "IFR feature flag used by fixture builder unit tests"
      cpp_varname: gFeatureFlagTestIFR
      incremental_rollout_phase: in_development
      fcv_gated: false

    featureFlagTestNonIFR:
      description: "Non-IFR feature flag used by fixture builder unit tests"
      cpp_varname: gFeatureFlagTestNonIFR
      default: false
      fcv_gated: false

server_parameters:
    spTestNeedsFeatureFlagToaster:
      description: "Server Parameter gated on featureFlagToaster"
      set_at: runtime
      cpp_varname: gSPTestFeatureFlagToaster
      cpp_vartype: bool
      test_only: true
      default: false
      condition:
        feature_flag: gFeatureFlagToaster
      redact: false

    spTestNeedsLatestFCV:
      description: "Server parameter gated on FCV >= latestFCV"
      set_at: runtime
      cpp_varname: gSPTestLatestFCV
      cpp_vartype: int
      test_only: true
      default: 0
      condition:
        min_fcv: $ver_str(latest)
      redact: false

    cwspTestNeedsLatestFCV:
      description: "Cluster server parameter gated on latest FCV"
      set_at: cluster
      omit_in_ftdc: false
      cpp_varname: gCWSPTestLatestFCV
      cpp_vartype: CWSPIntStorage
      test_only: true
      condition:
        min_fcv: $ver_str(latest)
      redact: false

    spTestNeedsFeatureFlagBlender:
      description: "Server Parameter gated on featureFlagBlender"
      set_at: runtime
      cpp_varname: gSPTestFeatureFlagBlender
      cpp_vartype: int
      test_only: true
      default: 0
      condition:
        feature_flag: gFeatureFlagBlender
      redact: false

    cwspTestNeedsFeatureFlagBlender:
      description: "Cluster server Parameter gated on featureFlagBlender"
      set_at: cluster
      omit_in_ftdc: false
      cpp_varname: gCWSPTestFeatureFlagBlender
      cpp_vartype: CWSPIntStorage
      test_only: true
      condition:
        feature_flag: gFeatureFlagBlender
      redact: false
