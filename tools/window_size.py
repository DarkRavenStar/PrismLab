"""Shared validation for launcher display sizes."""
import argparse
import re


def parse_size(value):
    match = re.fullmatch(r"([0-9]+)x([0-9]+)", value)
    if not match or any(int(part) < 1 or int(part) > 2147483647 for part in match.groups()):
        raise argparse.ArgumentTypeError("size must be WIDTHxHEIGHT with positive integer dimensions")
    return value
