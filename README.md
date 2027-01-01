A rubbish regular expression library

Vibe coded this yesterday. The idea is to create something with 80% of the
features of PCRE, but 10% of the code size. Not sure if that is possible.
This certainly isn't that yet.

## Regression tests

Run the suite on Linux with Python 3, GCC, and a linker that supports `--wrap`.

```sh
python3 tests/test_regex.py -v
```

The suite builds in a temporary directory and checks the regex API directly.
