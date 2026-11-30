# Span registry code generation with Weaver

This package is a code generator for spans, and works much like IDL: you describe spans
declaratively in YAML, and the build turns that description into C++, so the code can never drift
from the registry.

The generator is [Weaver](https://github.com/open-telemetry/weaver), OpenTelemetry's tool for
working with registries of semantic conventions. The build downloads a pinned Weaver binary
(`buildscripts/bazel_rules_mongo/weaver`) and runs it through `generate.py`. Weaver loads the
registry, then renders it through Jinja templates:

![The span registry, the Jinja template with its Weaver configuration, and the Weaver binary feed generate.py, which produces span_names.h as a genrule output consumed by the :span_names and :span libraries.](codegen_flow.png)

The package contains the span registry (the YAML files under `registry/`), the C++ code templates
(`templates/cpp/`), and the glue that runs the generator.

## Layout

- `registry/model/*.yaml` — the span registries, in Weaver semconv format.
- `templates/cpp/*.j2` — the Jinja templates that processes registry YAML files and generates code.
- `templates/cpp/weaver.yaml` — the generator configuration: which templates run, over what filter,
  with which type mappings.
- `generate.py` — the runner the build invokes.

## Defining a new span

Add a group to the registry file for its domain (or start a new file for a new domain):

```yaml
- id: my_component.my_operation # the OpenTelemetry span name
  type: span
  span_kind: internal # internal, server, client, producer, or consumer
  brief: What this span covers. # becomes the generated constant's comment
  stability: development
  annotations:
    mongo.class_name: MyOperation # required: the generated constant is k<ClassName>
```

The generated header has a `SpanName` constant for each span, named `span_names::k<ClassName>`.
Group ids must be unique across all registry files.

Full field reference: the
[Weaver semconv syntax](https://github.com/open-telemetry/weaver/blob/main/schemas/semconv-syntax.md).
