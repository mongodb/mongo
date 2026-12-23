# Resmoke suite execution via Bazel

Each variant runs its suites two ways, chosen **per suite** by the
`incompatible_with_bazel_remote_test` tag:

- **RBE-compatible** → remotely on the **EngFlow cluster**
- **incompatible** → locally on the **Evergreen host**

The two sets are disjoint; their union is the variant's selected suites.

## Where suites run

Edges: **solid** = `depends_on` · **dotted** = activation or push-completion by the runner ·
**thick** = `bazel test` / results.

```mermaid
flowchart LR
    subgraph EVG["Evergreen hosts"]
        ADT["archive_dist_test<br/>(compile variant)"]
        RUN["resmoke_tests runner<br/>(fetches results)"]
        subgraph LocalTasks["local tasks — 1 per incompatible suite"]
            L1["//suite-1<br/>bazel test --installed_dist_test"]
            L2["//suite-2"]
            L3["//…"]
        end
    end
    RES["RBE result tasks<br/>(virtual — no host)"]
    subgraph EF["EngFlow cluster"]
        SCH["scheduler"] --> WK["workers<br/>(run compatible suites)"]
    end

    RUN ==>|"bazel test --config=remote_test"| SCH
    WK ==>|"test outputs (logs)"| RUN
    RUN -. "push-complete<br/>as each suite finishes" .-> RES

    RUN -. "activate early (--local-only)" .-> L1
    RUN -.-> L2
    RUN -.-> L3

    ADT -->|"depends_on"| L1
    ADT --> L2
    ADT --> L3

    classDef rbe fill:#dbeafe,stroke:#3b82f6;
    classDef loc fill:#fde68a,stroke:#d97706;
    classDef infra fill:#e5e7eb,stroke:#6b7280;
    class RUN,RES,SCH,WK rbe;
    class L1,L2,L3 loc;
    class ADT infra;
```

## Task generation

One `bazel_result_tasks_gen` runs
[generate_result_tasks.py](../../buildscripts/generate_result_tasks.py); per variant it emits both
sets.

```mermaid
flowchart TD
    G["bazel_result_tasks_gen<br/>→ generate_result_tasks.py"] --> V{"per variant"}
    V --> R["RBE set<br/>= ci-tags − incompatible"]
    V --> L["local set<br/>= ci-tags ∩ incompatible"]
    R --> RG["task GROUP resmoke_tests_results_&lt;variant&gt;<br/>virtual result task / suite · activate:false"]
    L --> LT["STANDALONE task / suite<br/>tag resmoke_local_test · activate:false<br/>depends_on archive_dist_test"]

    classDef rbe fill:#dbeafe,stroke:#3b82f6;
    classDef loc fill:#fde68a,stroke:#d97706;
    class R,RG rbe;
    class L,LT loc;
```

### Splitting a local suite over hosts

A local suite runs on one host, which only fits so many of its shards at a time. Tag the target
`split_across_<N>_hosts` to run it on `N` hosts instead. The generator then emits one task per host,
named `<target>_host_<i>_of_<N>`, under a display task with the target's own name.

Each host first takes its share of the tests, by a hash of each test's name, and then divides that
over `shard_count / N` Bazel shards. The hosts must agree on the split, or a test could be left out
of all of them, so it doesn't use the historic runtimes or the test selection, which every host
fetches for itself. To run one host's share locally, pass
`--test_arg=--hostShardIndex=<i> --test_arg=--hostShardCount=<N>`.

Every extra host repeats the setup, so only split suites that are the last to finish in a patch.

## Execution

The runner starts the local tasks **early** so they run while the remote batch runs. The RBE result
tasks are
[virtual tasks](https://docs.devprod.prod.corp.mongodb.com/evergreen/Project-Configuration/Virtual-Tasks):
they never take a host. As each suite finishes on EngFlow, the runner fetches its results and
**push-completes** its result task
([virtual_result_tasks.py](../../buildscripts/virtual_result_tasks.py)).

```mermaid
sequenceDiagram
    autonumber
    participant R as runner (Evergreen host)
    participant L as local tasks (Evergreen hosts)
    participant EF as EngFlow workers
    participant RBE as RBE result tasks (virtual)

    R->>L: activate early (--local-only)
    par local — on Evergreen host
        L->>L: download dist-test + bazel test --installed_dist_test
    and remote — on EngFlow
        R->>EF: bazel test --config=remote_test
        loop each suite's testSummary in build_events.json
            EF-->>R: test outputs
            R->>RBE: push-complete (status, test results, logs, artifacts)
        end
    end
    R->>RBE: teardown: complete the rest, then suites with core dumps
```

Each push-completion also carries the estimated remote execution spend of its suite: the hours its
test attempts held an EngFlow worker, the $ rate of a worker-hour in the suite's pool, and their
product. Evergreen records it as the result task's EngFlow cost and adds it to the version's cost.
The estimate comes from the suite's test timings in `build_events.json`
([engflow_invocation_cost.py](../../buildscripts/engflow_invocation_cost.py)), so it needs no call
to EngFlow. The runner's build is not attributed to any result task, and cached results cost
nothing.
