#!/usr/bin/env bash
# --check validates a YAML document through the reader, catalog and source
# checks of a launch, and starts nothing.

set -xeuo pipefail

srcd=$(cd $(dirname "$0") && pwd)
. ${srcd}/libtest.sh

echo "1..14"

workdir=$(mktemp -d /tmp/bwrap-config-check.XXXXXX)
trap 'rm -rf "$workdir"' EXIT
cd "$workdir"

# Runs --check on FILE, requires a refusal, and requires each regexp in the
# message. The document is parsed by bwrap itself, so the message is the one
# a launch would print.
expect_refusal() {
    local file=$1
    shift

    if ${BWRAP} --check "$file" 2> refuse.err; then
        fatal "accepted $file"
    fi
    local re
    for re in "$@"; do
        assert_file_has_content refuse.err "$re"
    done
}

cat > ok.yml <<'EOF'
from: host
options:
  - ro-bind: [/usr, /usr]
  - proc: [/proc]
command: [/bin/true]
EOF

${BWRAP} --check ok.yml
echo "ok - a valid document passes"

# The same document a launch would use, with a command that would leave a
# trace in the host directory bound at /out. A check must not run it.
cat > marker.yml <<EOF
options:
  - ro-bind: [/usr, /usr]
  - ro-bind: [/etc, /etc]
  - symlink: [usr/bin, /bin]
  - symlink: [usr/lib, /lib]
  - symlink: [usr/lib, /lib64]
  - bind: [$workdir, /out]
  - proc: [/proc]
  - dev: [/dev]
command: [/usr/bin/touch, /out/ran]
EOF
${BWRAP} --check marker.yml
assert_not_has_file ran
echo "ok - a check starts nothing"

printf 'options:\n  - proc: [/proc]\n' > nocmd.yml
expect_refusal nocmd.yml "missing 'command' key"
echo "ok - a document without a command is refused"

printf 'volumes: []\ncommand: [/bin/true]\n' > unknown.yml
expect_refusal unknown.yml "unknown configuration key"
echo "ok - an unknown key is refused"

printf 'options:\n  - no-such-option: []\ncommand: [/bin/true]\n' > badopt.yml
expect_refusal badopt.yml "Unknown option --no-such-option"
echo "ok - an unknown option is refused"

printf 'options:\n  - bind: [/only-one]\ncommand: [/bin/true]\n' > arity.yml
expect_refusal arity.yml "--bind takes two arguments"
echo "ok - a wrong argument count is refused"

# --check is a control of the invocation, not an operation a document may
# ask for, the same way a document cannot ask for --help.
printf 'options:\n  - check: [other.yml]\ncommand: [/bin/true]\n' > checkin.yml
expect_refusal checkin.yml "Configuration does not support --check"
echo "ok - --check is not a document option"

if ${BWRAP} --check absent.yml 2> refuse.err; then
    fatal "accepted a missing file"
fi
assert_file_has_content refuse.err "opening YAML configuration absent.yml"
echo "ok - a missing file is refused"

# The flag names the document, so the suffix that selects the positional form
# is not needed.
cp ok.yml ok.txt
${BWRAP} --check ok.txt
echo "ok - the file need not have a .yml suffix"

if ${BWRAP} --check ok.yml extra 2> refuse.err; then
    fatal "accepted arguments after the file"
fi
assert_file_has_content refuse.err "--check takes exactly one file"
echo "ok - anything after the file is refused"

if ${BWRAP} --check 2> refuse.err; then
    fatal "accepted --check without a file"
fi
assert_file_has_content refuse.err "--check takes an argument"
echo "ok - --check without a file is refused"

# An arguments file describes a command line, and a check is not one.
printf -- '--check\0ok.yml\0' > args.bin
if ${BWRAP} --args 3 3< args.bin 2> refuse.err; then
    fatal "accepted --check in an arguments file"
fi
assert_file_has_content refuse.err "--check not supported in arguments file"
echo "ok - --check is not accepted in an arguments file"

# The reader's 1 MiB bound applies to a check too.
dd if=/dev/zero of=big.yml bs=1024 count=1025 2>/dev/null
expect_refusal big.yml "exceeds"
echo "ok - an oversized document is refused"

${BWRAP} --help > help.txt
assert_file_has_content help.txt "--check FILE"
echo "ok - --check is documented in --help"
