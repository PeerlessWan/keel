#!/usr/bin/env bash
# Emit /tmp/rks-soak as a base64 tar on stdout so the local side gets byte-exact copies
# (ssh + a Windows console would otherwise mangle line endings/encoding).
tar czf - -C /tmp/rks-soak . 2>/dev/null | base64 -w0
echo
