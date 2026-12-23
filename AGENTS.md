Avoid commits, recommend the user to review your code and commit manually but you can write a commit message example to the user.
Before finishing any code change, always run local formatting, lint, and test checks (e.g., `cargo fmt --check`, `cargo clippy --all-targets -- -D warnings`, and unit tests/builds) so CI does not fail on formatting, lints, or tests.
