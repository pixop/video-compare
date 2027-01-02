# Working on video-compare

Keep the player responsive and the code easy to follow. Read the surrounding
functions, their callers and the relevant tests before deciding where a change
belongs. Treat regression prevention as part of every code change.

## Scope and design

- Make the smallest change that fully solves the problem. Keep unrelated
  cleanup, renaming and reformatting out of functional changes.
- Exercise particular restraint around decoding, seeking, frame synchronization,
  buffering, color conversion and rendering. Identify which behavior must stay
  the same and cover it with a regression test when changing these paths.
- Give each component a clear responsibility. Keep policy separate from I/O
  and presentation. Pass dependencies explicitly and keep mutable state close
  to its owner.
- Reuse the project's existing abstractions. Introduce a helper or interface
  when it gives a concept a clear name, removes duplicated decisions or
  isolates a dependency. Prefer composition and small interfaces. Avoid layers
  that only forward calls.
- Keep optional features optional. For example, the player owns frame selection
  and timing. PixVQA owns model execution and scoring. Built-in measurements
  and playback must work without the worker or its dependencies.
- Use RAII for resources and make ownership, lifetimes and thread boundaries
  clear. Account for failure, cancellation and shutdown as well as success.
- Keep shared code portable across Linux, macOS and Windows. Isolate
  platform-specific behavior at the boundary where it is needed.

## C++ readability

Write in small logical paragraphs. A single statement can be a paragraph.
Follow the change of thought through the function, including inside nested
blocks. The project's 2021–2022 style edits in `600c61c` and `ed144bb` are
useful examples of grouping and wrapping.

### Vertical whitespace

- Use one blank line between distinct operations. Separate setup, calculation,
  decisions, state changes, cleanup and the final result where they form
  separate steps.
- Group declarations by purpose. Give a derived value its own space when
  computing it is a separate step, even if the previous line is also a
  declaration.
- Usually leave a blank line before and after an independent condition, loop
  or switch. Keep a call and its immediate error check together when they
  read as one operation.
- Keep matching left/right or width/height calculations together. The same
  applies to parallel checks, related assignments and short sequences of
  calls that perform one operation.
- Give cleanup and the final return their own space after substantial work.
  Keep a short guard and its return together.
- Leave a blank line before a comment that introduces a new step. Keep the
  comment adjacent to the code it describes.
- Avoid consecutive blank lines and blank lines just inside braces. Separate
  function definitions with one blank line.

For example, converting units, computing a tolerance and making a decision
are three distinct steps.

```cpp
const double left_seconds = left_pts * seconds_per_tick;
const double right_seconds = right_pts * seconds_per_tick;
const double frame_seconds = frame_ticks * seconds_per_tick;

const double difference = left_seconds - right_seconds;
const double tolerance = std::max(frame_seconds, 1.0 / 120.0);

return difference < -tolerance;
```

### Expressions and layout

- Follow `.clang-format` for mechanical formatting. Use two spaces for
  indentation, attached braces and braces around conditional and loop bodies.
- Prefer direct control flow and descriptive names. Use `const` for values
  that stay fixed. Name intermediate results when they clarify a calculation.
  Keep simple expressions on one line and avoid unnecessary temporaries.
- Break long signatures after the opening parenthesis. Prefer one parameter
  per line and one initializer per line for substantial constructor lists.
  Avoid pushing a whole block far to the right to align with a long prefix.
- Use one logical entry per line and a trailing comma where supported in
  multiline data tables. Preserve matrix rows and columns with narrowly
  scoped `// clang-format off` and `// clang-format on` guards.
- Explain the reason for a decision, assumption or workaround. Omit comments
  that repeat the code, decorative banners and development history.

## Performance

- Consider the cost per frame and per pixel. Avoid unnecessary copies,
  allocations, conversions, blocking I/O and lock contention on playback
  and rendering paths. Bound queues and release frame references promptly.
- Reuse work when the inputs and lifetime are well defined. Check what
  invalidates cached data on seek, input change, resize or format change.
- Measure before and after optimizing with the same inputs and settings.
  Check output correctness alongside speed. For playback, consider frame
  pacing and peak memory as well as throughput.

## User-facing changes

Match the existing console and UI wording. Keep messages short and actionable.
Reserve diagnostic detail for verbose output. Keep help, controls and the
README consistent. Put detailed setup and reference material under `docs/`.

## Testing and regression prevention

- Before editing, identify what should change and what must keep working.
  Run the relevant tests first when a baseline would help distinguish a
  regression from an existing failure.
- For a bug fix, reproduce the problem with the smallest practical test.
  Whenever possible, verify that it fails for the expected reason before
  the fix and passes afterwards. Keep the test in the suite.
- For new behavior, test the normal case, relevant boundaries and likely
  failures. Check the existing default path too. An optional feature should
  have coverage with the feature disabled or its dependency unavailable.
- For refactoring and optimization, compare observable results before and
  after on identical inputs. For example, after a seek, check which frames
  are displayed on both sides and whether playback resumes in sync.
- Prefer small, deterministic fixtures and assertions on observable behavior.
  Use an independent reference for numerical results where practical.
  Investigate differences before updating expected values or tolerances.
- Start with a focused test such as `make check-one TEST=controls`. Run
  `make check` for C++ changes and `make integration` for playback changes.
  For shared PixVQA protocol files, also run
  `make check-pixvqa-contract PIXVQA_SOURCE=/path/to/pixvqa`.
- Scale coverage to risk. Changes to shared timing, threading or rendering
  code deserve broader checks than a local UI change. Exercise the real
  playback or hardware path when a mock cannot expose the regression.

## Before finishing

1. Read each changed function in full. Check the grouping of statements,
   especially dense declarations and transitions between operations.
2. Format the changed C++ sections and inspect the diff. Preserve deliberate
   spacing and review any braces inserted by clang-format. For formatting-only
   work, preserve behavior, expressions, names, comments and execution order.
3. Rerun the relevant tests against the final changes. Investigate failures
   and check whether they also occur on the original revision.
4. Run `git diff --check`. Report what was tested and any relevant gaps,
   especially hardware or platform paths that could not be exercised.
