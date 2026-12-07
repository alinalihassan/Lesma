# Planned releases

Releases are made by CI after every push to `dev` that changes what ships, with a version chosen
from the pull requests merged since the last release (`scripts/release.py`). Nothing here is
needed for that.

A file `vX.Y.Z.md` plans a release by hand: the next release is at least that version (use it for
a major release), and the file's Markdown goes at the top of its notes, above the list of pull
requests. A `<!-- since: YYYY-MM-DD -->` line in it lists only the pull requests merged from that
day. The file stays here afterwards as the record of what was written.
