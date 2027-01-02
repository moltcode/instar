#!/bin/sh
set -eu
cd "$(dirname "$0")/.."
exec uv run -q --no-project --python 3.13 \
  --with tiktoken==0.12.0 \
  --with tree-sitter==0.25.2 \
  --with tree-sitter-go==0.25.0 --with tree-sitter-python==0.25.0 \
  --with tree-sitter-rust==0.24.0 --with tree-sitter-typescript==0.23.2 \
  python tests/token_density/measure.py "$@"
