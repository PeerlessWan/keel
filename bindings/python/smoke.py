import os
import sys

sys.path.insert(0, os.path.dirname(__file__))
os.environ.setdefault("KEEL_C_LIB", "libkeel_c.so")
import keel

print("python_abi", keel.abi_version())
