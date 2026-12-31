# Contributing to Tashdeb

Bug reports, ideas and pull requests are welcome. For anything larger than a small fix, please [open an issue](https://github.com/RahmatullohIsmoilov/tashdeb/issues/new/choose) first, so we can agree on the approach before you spend time on it.

## Translate

Translations need no C++. See [languages/README.md](languages/README.md).

## Build and test

Follow the build steps in the [README](README.md#build). All tests must pass before you open a pull request:

```bash
ctest --test-dir build -C Release --output-on-failure
```

## Code rules

- **C++20 only.** Compiler extensions are off, and the code must build with MSVC on Windows and GCC on Linux.
- **Names.** C++ types live in `namespace tashdeb`. Exported C symbols start with `td_`.
- **Keep OS code in `src/backend/`.** Headers such as `<windows.h>` and `<sys/ptrace.h>` must never be included from `src/core/` or `src/ui/`.
- **Respect the threads.** Only the debugger worker thread may touch the traced process. The UI thread must never wait for it.
- **No heap allocation in the per-frame UI code.**
- **No words in the code.** Texts of the window go into `languages/en.txt`, so that they can be translated.
- **Own resources with RAII.** This covers Windows handles, threads, Linux process IDs and temporary breakpoints.
- **No new dependencies** without discussing them in an issue first. If one is added or updated, update [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) too.

## Pull request checklist

- [ ] It does one thing, and the description says what and why.
- [ ] It adds no compiler warnings in Tashdeb's own code.
- [ ] New behavior has a test, and all tests pass.
- [ ] The Windows and Linux builds on GitHub are green.
- [ ] Claims about speed come with `Release` build measurements and say whether they ran on bare metal or in a VM.

## License

Tashdeb is licensed under the [Apache License 2.0](LICENSE). Unless you say otherwise, anything you submit for inclusion is licensed under the same terms, as section 5 of the license describes.
