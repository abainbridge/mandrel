A rubbish regular expression library

Vibe coded this yesterday. The idea is to create something with 80% of the
features of PCRE, but 10% of the code size. Not sure if that is possible.
This certainly isn't that yet.

## Tests

Run the suite with Bash, GCC, and a linker that supports `--wrap`.

```sh
./tests/run.sh
```

The script builds the C tests in a temporary directory and stops at the first
build or test failure. The suite checks regex behavior, allocation failures,
strict C11 compilation, stack frame size, and performance scaling.

The search benchmarks scan `tests/sherlock.txt` and report throughput in MB/s
using CPU time. One MB is 1,000,000 bytes. File loading, callback line indexing,
and pattern compilation happen before the search timer starts. The callback
rate uses the original file size, including line endings. The flat multiline
and callback benchmarks report the count of non-overlapping `imm.*nse`
matches in the full file.
