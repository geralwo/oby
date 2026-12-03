#!/usr/bin/env python3
"""Compare Oby's regex subset with Python re (ASCII), deterministically.

Run after ./compile.sh: python3 tools/regex_differential.py [--oby build/oby]
The generated Oby source is kept in build/regex-differential.oby for debugging.
Only shared syntax is tested; Oby's strict $ and byte-specific rules have
dedicated tests in tests/regex_test.oby.
"""

import argparse
import itertools
import json
from pathlib import Path
import random
import re
import subprocess


def random_pattern(rng, depth):
    if depth <= 0:
        return rng.choice(["a", "b", "[ab]", "[^b]", "", "(a)", "(b)"])
    choice = rng.randrange(4)
    if choice == 0:
        return "(?:" + random_pattern(rng, depth - 1) + "|" + random_pattern(rng, depth - 1) + ")"
    if choice == 1:
        return random_pattern(rng, depth - 1) + random_pattern(rng, depth - 1)
    return "(" + random_pattern(rng, depth - 1) + ")" + rng.choice(
        ["*", "+", "?", "*?", "+?", "{0,2}", "{1,3}?"]
    )


def quote(value):
    return "null" if value is None else json.dumps(value)


def main():
    root = Path(__file__).resolve().parents[1]
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--oby", type=Path, default=root / "build/oby")
    options = parser.parse_args()
    patterns = [
        "(a|ab)", "(ab|a)", "(a*)a", "(a*?)a", "(a+)(a*)",
        "(a|b)+", "(a|b)+?", "(a)?(b*)", "(a*)(b*)",
        "((a|b)*)", "(a|aa)*", "(aa|a)*", "(a|aa)*?",
        "(a{0,3})(a*)", "(a{1,3}?)(a+)", "(ab|a)b?",
        "(?:(a)|b)+", "a*|b", "a*?|b", "(a?)*", "(a*)*",
        "(?:a?)*b", "((ab)?)*", "(a?)+", "(a|)*",
    ]
    rng = random.Random(7319)
    patterns += [random_pattern(rng, 3) for _ in range(100)]
    texts = ["".join(chars) for n in range(5) for chars in itertools.product("ab", repeat=n)]
    lines = ['check := (int ok, String label) { if not ok { panic(label) } }']
    cases = 0
    for pattern in patterns:
        reference = re.compile(pattern, re.ASCII)
        for text in texts:
            cases += 1
            label = f"{pattern!r} on {text!r}"
            lines += [f"test{cases} := () {{", f"m := /{pattern}/.find({quote(text)})"]
            match = reference.search(text)
            if match is None:
                lines.append(f"check(m == null, {quote(label)})")
            else:
                lines.append(f"check(m != null, {quote(label)})")
                for group in range(reference.groups + 1):
                    lines.append(
                        f"check(m.group({group}) == {quote(match.group(group))}, "
                        f"{quote(label + ' group ' + str(group))})"
                    )
                    start, end = match.span(group)
                    lines.append(
                        f"check(m.start({group}) == {start} and m.end({group}) == {end}, "
                        f"{quote(label + ' offsets ' + str(group))})"
                    )
            full = int(reference.fullmatch(text) is not None)
            lines.append(f"check(/{pattern}/.full_match({quote(text)}) == {full}, {quote(label + ' full match')})")
            lines += ["}", f"test{cases}()"]
    target = root / "build/regex-differential.oby"
    target.parent.mkdir(exist_ok=True)
    target.write_text("\n".join(lines) + "\n", encoding="utf-8")
    subprocess.run([str(options.oby.resolve()), str(target)], cwd=root, check=True)
    print(f"regex differential ok ({cases} search/capture/full-match cases)")


if __name__ == "__main__":
    main()
