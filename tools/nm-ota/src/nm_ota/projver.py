"""`nm-project-version`: read and bump a firmware project's version, which lives in git tags."""
import argparse
import sys

from . import gitver
from .errors import NmOtaError

PARTS = ("major", "minor", "patch")


def bumped(order, part):
    major, minor, patch = order[:3]
    if part == "major":
        return major + 1, 0, 0
    if part == "minor":
        return major, minor + 1, 0
    return major, minor, patch + 1


def bump(project_dir, part):
    """Tags HEAD with the next version; returns the tag. Refuses a dirty tree."""
    version, order, dirty = gitver.describe_project(project_dir)
    if dirty:
        raise NmOtaError("the tree has uncommitted or new files (%s); commit them first" % version)
    tag = "v%d.%d.%d" % bumped(order, part)
    gitver._git(project_dir, "tag", "-a", tag, "-m", tag)
    return tag


def main(argv=None):
    ap = argparse.ArgumentParser(prog="nm-project-version", description=__doc__)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("show", help="print the version a build of this project would carry")
    p.add_argument("project", nargs="?", default=".")
    p = sub.add_parser("bump", help="tag a clean tree as the next release")
    p.add_argument("part", choices=PARTS)
    p.add_argument("project", nargs="?", default=".")
    args = ap.parse_args(argv)
    try:
        if args.cmd == "show":
            print(gitver.describe_project(args.project)[0])
        else:
            tag = bump(args.project, args.part)
            print("tagged %s; publish it with: git push origin %s" % (tag, tag))
    except NmOtaError as e:
        print("error: %s" % e, file=sys.stderr)
        return 1
    return 0


def entry():
    sys.exit(main())


if __name__ == "__main__":
    entry()
