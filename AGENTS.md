# AGENTS.md

- This repository owns native video decoder development and versioned binary releases for Lichtblick.
- Git is the source of truth; no Notion synchronization unless requested.
- Discussion is read-only. Work in small scoped changes, validate locally where possible, and merge routine verified changes without repeated confirmation.
- Remote builds are manual/asynchronous. Trigger when needed, report the run URL, and stop; never continuously poll CI.
- Prioritize a persistent service with independent per-stream FFmpeg contexts, timestamped JPEG output, reset/seek and bounded resources. Validate actual playback before expanding platform coverage.
- Publish immutable component versions with SHA-256 checksums and required license/source notices. Never require consumers to use unpublished artifacts.
- No private recordings, credentials or business data in this public repository.
