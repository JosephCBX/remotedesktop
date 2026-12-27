# Release artifacts

When packaging a Lantern update, verify the new package before removing superseded Lantern release archives and extracted builds for the same platform and architecture from `out/`. Keep the latest usable package for each platform and architecture, along with its current extracted build if present. Leave logs, benchmarks, source snapshots, and working checkouts alone. Check that Windows sign-in hosting does not point to a build being removed.
