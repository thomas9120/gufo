# Extension-owned DeepSeek contracts

The DeepSeek V4 Flash removal drops `JsonConstraint::ToolFormat::kDeepSeek`
from `gufo/ext/sampling.hpp` and `TextModelPreset::kDeepSeekV4Flash` from
`gufo/ext/text.hpp`. Existing extensions need to update their API floor to
`>= 0.4.0` and rebuild.

A provider using DSML registers its own `ToolDialect` with
`JsonConstraint::ToolSyntax` and `TaggedArguments`, as the DeepSeek V4.1 Flash
extension does. Providers that used the sampling preset supply their own
`TextSamplingDefaults`.
