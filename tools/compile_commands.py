"""Export Fleet's Bazel C++ compile actions for clangd after a build."""

import json
import subprocess
import sys
from pathlib import Path


def main():
    root = Path(__file__).resolve().parents[1]
    flags = sys.argv[1:]

    def bazel(*args):
        return subprocess.check_output(["bazel", *args], cwd=root, text=True)

    directory = bazel("info", "execution_root").strip()
    query = 'mnemonic("CppCompile", //...)'
    actions = json.loads(
        bazel("aquery", query, "--output=jsonproto", "--include_artifacts=false", *flags)
    )
    entries = []
    for action in actions["actions"]:
        # GCC-specific path rewriting is unsupported by clangd.
        args = [arg for arg in action["arguments"] if arg != "-fno-canonical-system-headers"]
        source = args[args.index("-c") + 1]
        entries.append({
            "directory": directory,
            "file": str(root / source),
            "arguments": args,
        })

    entries.sort(key=lambda entry: entry["file"])
    output = root / "compile_commands.json"
    output.write_text(json.dumps(entries, indent=2) + "\n")
    print(f"Wrote {len(entries)} commands to {output}")


if __name__ == "__main__":
    main()
