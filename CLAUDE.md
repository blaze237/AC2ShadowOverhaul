# Project notes

## Tests

Always ask the user before running the test suite (`tests/run_tests.sh`), including a single suite of
it. Running it all the time slows down rapid iteration. Don't run it on your own to check a change: finish the
change, say it hasn't been tested, and ask whether to run the tests, naming the suites that cover it
(`tests/run_tests.sh water`, for example).

Building the mod with `build.sh` is fine without asking.
