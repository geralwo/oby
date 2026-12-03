"""Packs specialize away in source, emitted source, bytecode, and bundles."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile

root = Path(__file__).resolve().parents[1]
oby = Path(os.environ.get("OBY_TEST_EXECUTABLE", root / "build/oby")).resolve()
checks = 0


def run(*arguments, cwd=root, message=None, executable=oby):
    global checks
    result = subprocess.run([str(executable), *map(str, arguments)], cwd=cwd,
                            capture_output=True, timeout=90)
    assert result.returncode == 0, (arguments, result.returncode, result.stdout, result.stderr)
    if message:
        assert message in result.stdout, (arguments, result.stdout, result.stderr)
    checks += 1
    return result


with tempfile.TemporaryDirectory(prefix="parameter-packs-", dir=root / "build") as temporary:
    work = Path(temporary)
    source = root / "tests/parameter_pack_test.oby"
    run(source, message=b"parameter packs ok")
    emitted = run("-emit", source).stdout
    copy = work / "emitted.oby"
    copy.write_bytes(emitted)
    run(copy, message=b"parameter packs ok")
    assert run("-emit", copy).stdout == emitted, "pack source emission is not stable"
    dist = work / "dist"
    dist.mkdir()
    run("--compile", source, dist / "packs.obc")
    run("--run-bytecode", dist / "packs.obc", message=b"parameter packs ok")
    run("--bundle", source, dist / "packs")
    relocated = work / "relocated"
    shutil.copytree(dist, relocated)
    run(executable=relocated / "packs", cwd=work, message=b"parameter packs ok")

    # Display names are bounded, but specialization identity must include the
    # entire pack. These two shapes differ beyond the display truncation point.
    declarations = ", ".join(f"int a{i}" for i in range(24))
    arguments = ", ".join("1" for _ in range(24))
    long_pack = work / "long.oby"
    long_pack.write_text("""invoke := <R, Args...>(Args... inputs, (Args...) -> R op) -> R {
    return op(inputs...)
}
""" + f"first := ({declarations}, int tail) -> int {{ return tail }}\n" +
        f"second := ({declarations}, float tail) -> int {{ return int(tail) }}\n" +
        f"assert(invoke({arguments}, 42, first) == 42)\n" +
        f"assert(invoke({arguments}, 43.0f, second) == 43)\n" +
        "print(\"long packs ok\\n\")\n")
    run(long_pack, message=b"long packs ok")
    run("--compile", long_pack, dist / "long.obc")
    run("--run-bytecode", dist / "long.obc", message=b"long packs ok")

print(f"parameter pack artifacts ok ({checks} checks)")
