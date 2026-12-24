# Contributing

This repository is the recording build of the [Ballest plugin manager](https://github.com/AnythingGoes-ballest/ballest-plugin-manager).
A change that has nothing to do with recording belongs there: it reaches this build when the stock version is merged. For
the PB Recorder window, its settings and its texts, see [ballest-PB-Recorder](https://github.com/winterkid09/ballest-PB-Recorder).

## Before you start

Open an issue for anything bigger than a fix, so the approach is agreed first. For a bug, attach the log (the plugin
manager's settings, **Open host.log**), the Windows version, the graphics card, and what you did.

## Build and test

[docs/host.md](docs/host.md) has what you need installed. Then, in Git Bash on Windows or in bash on Linux:

```bash
./build.sh               # build/version.dll; no warnings should appear
tools/tests/run.sh       # the offline tests; also PB Recorder's, when it is checked out next to this folder
./install.sh --from-build
```

`RECORDING_TEST=1 tools/tests/run.sh` also records a real window (Windows with a graphics card). Try anything that touches
recording in the game as well, on the test map (3805348161) or a map of your own, never on others' leaderboards.

A changed plugin API needs an entry in `docs/api-examples.txt` and a test in `tools/api-tests`:

```bash
python tools/api_tests.py --coverage
python tools/gen_api_docs.py && mkdocs build --strict     # pip install -r requirements-docs.txt
```

## Pull requests

- Branch from `main`, one subject per pull request, and say what you tested and what you couldn't.
- Write commit messages that say what changed and why, so the history can be read without the code.
- Add a line to `CHANGELOG.md` under **Unreleased** for anything a player notices.
- No built files (`.dll`, `.exe`, `.zip`, ...) and no `Console::` in plugins: `tools/review_guard.py` refuses both.
- Recording code goes in `src/host/recorder`. It runs beside a race, so nothing may block the game's thread.
- Comments say why, in plain words. Log messages are for a player reading them: what happened and what it means.

By contributing you agree that your change is under this repository's [MIT license](LICENSE).
