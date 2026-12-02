#
# Copyright (c) 2026 Marco Peereboom <marco@peereboom.us>
#
# Permission to use, copy, modify, and distribute this software for any
# purpose with or without fee is hereby granted, provided that the above
# copyright notice and this permission notice appear in all copies.
#
# THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
# WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
# MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
# ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
# WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
# ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
# OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
#

#
# mk/commits.mk -- check-commits: each commit after BASE has a subject
# "type(scope): subject": a known type, a scope, lowercase after the
# colon, 50 characters at most, no period at the end.
#
#	make -f mk/commits.mk check-commits BASE=origin/main
#

BASE ?=		origin/main
COMMIT_TYPES =	feat|fix|refactor|test|docs|perf|chore

check-commits:
	@s=$$(git log --no-merges --format=%s $(BASE)..HEAD) || exit 1; \
	[ -z "$$s" ] || printf '%s\n' "$$s" | LC_ALL=C awk \
	    -v re='^($(COMMIT_TYPES))\\([a-z0-9][a-z0-9_./-]*\\): [a-z0-9]' \
	    '$$0 !~ re || length($$0) > 50 || /\.$$/ { \
		print "check-commits: bad subject: " $$0; bad = 1 } \
	    END { exit bad }'

.PHONY: check-commits
