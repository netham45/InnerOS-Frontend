#!/usr/bin/env python3
"""Build the sparse residency shader probe for the Linux Venus guest."""
from pathlib import Path
import subprocess

SOURCE = Path(__file__).resolve().parent
OUTPUT = SOURCE.parents[1] / 'build' / 'guest' / 'sparse-residency'


def main():
    OUTPUT.mkdir(parents=True, exist_ok=True)
    subprocess.run(['glslangValidator', '-V', '-S', 'comp',
                    '-o', str(OUTPUT / 'sparse_residency.spv'),
                    str(SOURCE / 'sparse_residency.comp')], check=True)
    subprocess.run(['cc', '-std=c11', '-O2', '-Wall', '-Wextra',
                    str(SOURCE / 'sparse_residency.c'), '-lvulkan',
                    '-o', str(OUTPUT / 'sparse_residency')], check=True)
    print(OUTPUT)


if __name__ == '__main__':
    main()
