# AyaneStorm Agent Instructions

These instructions apply to the entire repository. Their aim: no tokens wasted on useless tasks, no mess.

## Language and Working Style

- Use English unless the user requests another language.
- Minimal wording that carries the meaning: short, direct answers, no decoration.
- Check facts instead of guessing; ask the user when intent is unclear.
- Keep command output out of context unless needed: filter it to the wanted lines (`grep`, `tail`, `head`, counts) instead of printing whole builds, logs, test runs or files. Read files in ranges, not whole, unless the user asks for a whole read.
- Do not spawn multiple agents. THIS IS REQUIRED. No getting around it.

## Editing Rules

- Preserve compatibility with frequent merges from the Second Life upstream repository.
- Edits to Firestorm-owned files (`fs*.cpp`, `fs*.h`, `fs*.xml`) or Second-Life-owned files (`ll*.cpp`, `ll*.h`, `ll*.xml`) MUST be as small as possible, only when strictly needed, and enclosed in ownership-tag comments:

```cpp
// <AS:Chanayane> explanatory comment
// original code commented here;
new code here;
// </AS:Chanayane>
```

- Keep the original code commented inside the ownership tags when replacing existing code.
- Files we created need no tag comments, but they do need comments. In them, do the work properly: no half measures or interim versions to be replaced later.
- Substantial functionality goes in a new module instead of enlarging an upstream or shared module. For example, `fsexactoit` offloads functionality to avoid polluting `llpoolalpha` and `llpipeline`.
- Author should be "chanayane@firestorm"
- Use LF, not CRLF, for line endings. Do not run line-ending or whitespace checks (`file`, `git diff --check`).

## Documentation and Research

- Project documentation belongs in `/doc`.
- When researching a technical question, record the findings in a clearly named Markdown (`.md`) file under `/doc`, with descriptive headings and searchable terms so another agent can reuse them.

## Git Safety

- Only read-only Git commands (status, diff, log, show). Anything that mutates is FORBIDDEN: reset, rebase, merge, mv, checkout, commit, stash, push, pull...
- Run `git status`/`git log` when the task needs them (for example before suggesting a commit message). Do not print large diffs for self-review.

## Building and Testing

- The user builds the viewer. Never start a viewer build.
- Standalone test programs (e.g. `asrenderer_test`) may be built and run by the agent.
- `bok` means "build OK but NOT tested at runtime".
- `bokt` means "build OK and tested at runtime".
- The build script DELETES the shader cache. Do NOT ever challenge that. A stale cache is NEVER the cause of issues.
- Do NOT edit files when I say I am building the project. For any reason.
- Batch changes per viewer build; do not ask for a rebuild for every minimal change. Builds take a long time.
- No bumping shader version during development. It forces a build that triggers Link Time Optimization which takes a lot of time.

## Windows and WSL Paths

- This is a Windows-based project.
- When operating in WSL, convert WSL paths such as `/mnt/e/...` to their Windows form (for example, `E:\...`) whenever a path is intended for Windows tools, commands, or user instructions.
- Use Git for Windows, not Git for WSL, to perform Git operations. The path is "C:\Program Files\Git\cmd\git.exe" or "/mnt/c/Program\ Files/Git/cmd/git.exe" from WSL. Git for Windows will need to be ran outside of Sandbox for Codex-based agents.

## Logs

Logs can be checked at %APPDATA%\AyaneStorm_x64\logs and in particular AyaneStorm.log

## Plan mode

Once a plan is approved, copy the raw plan file to `/doc` with a name matching the other AyaneStorm documents, using `cp` or `Copy-Item`. Never regenerate or re-type it (no apply_patch, no Write).

## Shaders

Validate every shader you create or edit before handing off, with the Khronos validator at `.glslang/bin/glslang.exe`:
- The viewer prepends the `#version` line, so validate a temporary copy (in your scratchpad, never in the repo) with `#version 410 core` prepended.
- The copy's extension selects the stage: `.frag` for `*F.glsl`, `.vert` for `*V.glsl`.
- Example (Git Bash): `{ echo "#version 410 core"; cat asFooF.glsl; } > "$SCRATCH/check.frag" && .glslang/bin/glslang.exe "$SCRATCH/check.frag"`
- Fix every reported error (including reserved keywords used as names). This checks GLSL 4.10 syntax and semantics only; driver-specific issues and link-time limits still need the user's runtime test.
