#!/bin/sh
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

# doc_cite.sh -- each citation of a markdown doc names what is in it.
# A doc path followed by a quoted string, with or without a comma, cites
# a heading.  A doc path followed by decision, rule, risk, PR or step
# and numbers ("decisions 24 to 31", "steps 2, 3 and 5") cites numbered
# items.  A citation may run over lines and their comment leaders; a
# path broken at a hyphen is joined.  The path is read from the citing
# file's directory, then the root, then doc/.
#
# Each broken one is printed as file:line: doc "Heading" not found;
# exit 1 when there is one.
#
# Usage: sh doc_cite.sh root file ...

set -u
# Bytes, not characters: the docs and sources are not all valid UTF-8.
LC_ALL=C
export LC_ALL
[ $# -ge 1 ] || { echo "usage: doc_cite.sh root file ..." >&2; exit 2; }
cd "$1" || exit 2
shift
exec awk '
BEGIN {
	nkind = split("decision rule risk pr step", kind, " ")
	NUMBERED = kind[1]
	for (i = 2; i <= nkind; i++)
		NUMBERED = NUMBERED "|" kind[i]
	# "decisions 24 to 31", "steps 2, 3 and 5": a range by its ends.
	NUMBERED = "^,?[ \t]+(" NUMBERED ")s?[ \t]+[0-9]+" \
	    "(([ \t]*,[ \t]*(and[ \t]+)?|[ \t]+(and|to)[ \t]+)[0-9]+)*"
	for (i = 1; i < ARGC; i++)
		scan(ARGV[i])
	exit bad > 0
}

function exists(f,	l, r) {
	r = (getline l < f)
	close(f)
	return r >= 0
}

function norm(p,	n, i, a, o, k) {
	n = split(p, a, "/")
	k = 0
	for (i = 1; i <= n; i++) {
		if (a[i] == "." || a[i] == "")
			continue
		if (a[i] == ".." && k > 0 && o[k] != "..") {
			k--
			continue
		}
		o[++k] = a[i]
	}
	p = o[1]
	for (i = 2; i <= k; i++)
		p = p "/" o[i]
	return p
}

# What a citation of doc f may name, once each doc.  A heading is named
# by its text after the hashes, or by its title, the text before " ("
# or ": ", as "The trusted path" names "### The trusted path (decision
# 8)".  The bold lead of a paragraph or a list item, "**The fuzzers.**"
# or "- **One device view.**", is named as a heading is.  A numbered
# item "N. " is named by each kind its ## section heading has, as
# "decision N" in "## Decisions" or "pr N" in "## The PR split"; "step
# N" also names the doc whose title, its # heading, ends "step N".
function load(f,	l, fence, t, w, a, i, kinds, kn) {
	if (f in loaded)
		return
	loaded[f] = 1
	fence = 0
	kinds = ""
	while ((getline l < f) > 0) {
		if (l ~ /^[ \t]*(```|~~~)/) {
			fence = !fence
			continue
		}
		if (fence)
			continue
		if (l ~ /^#+[ \t]/) {
			t = l
			sub(/^#+[ \t]+/, "", t)
			sub(/[ \t]+$/, "", t)
			head[f, t] = 1
			if (match(t, / \(|: /))
				head[f, substr(t, 1, RSTART - 1)] = 1
			if (l ~ /^#[ \t]/ && match(t, /[Ss]tep [0-9]+$/))
				item[f, "step", substr(t, RSTART + 5) + 0] = 1
			if (l !~ /^##[ \t]/)
				continue
			w = " " tolower(t) " "
			gsub(/[^a-z0-9]+/, " ", w)
			kinds = ""
			for (i = 1; i <= nkind; i++)
				if (index(w, " " kind[i] " ") ||
				    index(w, " " kind[i] "s "))
					kinds = kinds " " kind[i]
			continue
		}
		if (match(l, /^[ \t]*(- )?\*\*[^*]+\*\*/)) {
			t = substr(l, 1, RLENGTH - 2)
			sub(/^[^*]*\*\*/, "", t)
			sub(/[.:]$/, "", t)
			head[f, t] = 1
		}
		if (kinds != "" && match(l, /^[0-9]+\.[ \t]/)) {
			kn = split(kinds, a, " ")
			for (i = 1; i <= kn; i++)
				item[f, a[i], substr(l, 1, RLENGTH - 2) + 0] = 1
		}
	}
	close(f)
}

function broken(src, ln, what) {
	printf "%s:%d: %s not found\n", src, ln, what
	bad++
}

# One citation of path p on line ln of src; rest is what follows p.
function cite(src, ln, p, rest,	h, r, k, doc, n, a, i) {
	if (match(rest, /^,?[ \t]+"[^"]+"/)) {
		h = substr(rest, 1, RLENGTH)
		sub(/^[^"]*"/, "", h)
		sub(/"$/, "", h)
		gsub(/[ \t]+/, " ", h)
		if ((doc = cited(src, ln, p)) != "" && !((doc, h) in head))
			broken(src, ln, doc " \"" h "\"")
		return
	}
	if (!match(tolower(rest), NUMBERED))
		return
	r = tolower(substr(rest, 1, RLENGTH))
	sub(/^,?[ \t]+/, "", r)
	k = r
	sub(/s?[ \t].*/, "", k)
	sub(/^[a-z]+[ \t]+/, "", r)
	if ((doc = cited(src, ln, p)) == "")
		return
	n = split(r, a, /[^0-9]+/)
	for (i = 1; i <= n; i++)
		if (a[i] != "" && !((doc, k, a[i] + 0) in item))
			broken(src, ln, doc " " k " " (a[i] + 0))
}

# The doc path p names from file src, loaded; "" when there is none,
# said as broken.
function cited(src, ln, p,	d, doc) {
	d = src
	sub(/[^\/]*$/, "", d)
	if (d != "" && exists(d p))
		doc = norm(d p)
	else if (exists(p))
		doc = norm(p)
	else if (p !~ /\// && exists("doc/" p))
		doc = "doc/" p
	else {
		broken(src, ln, p)
		return ""
	}
	load(doc)
	return doc
}
# Each line with its comment leader off, joined to the next four, so a
# citation is found across lines; a line ending in a hyphen is joined
# with no space.  Each path is taken on the line it starts on.
function scan(src,	l, n, k, j, w, len, from, m, p) {
	n = 0
	while ((getline l < src) > 0) {
		sub(/^[ \t]*\+?[ \t]*([*#]+)?[ \t]*/, "", l)
		line[++n] = l
		join[n] = l ~ /[A-Za-z0-9]-$/ ? "" : " "
	}
	close(src)
	join[0] = " "
	for (k = 1; k <= n; k++) {
		if (index(line[k], ".md") == 0 && join[k] == " ")
			continue
		len = length(line[k])
		w = join[k - 1] == "" ? substr(line[k - 1], length(line[k - 1])) : " "
		w = w line[k]
		for (j = k + 1; j <= n && j <= k + 4; j++)
			w = w join[j - 1] line[j]
		from = 1
		while (from <= len && match(substr(w, from),
		    /[^A-Za-z0-9_.\/-][A-Za-z0-9_.\/-]*[A-Za-z0-9_-]\.md/)) {
			m = from + RSTART
			if (m - 1 > len)
				break
			p = substr(w, m, RLENGTH - 1)
			from = m + RLENGTH - 1
			if (substr(w, from, 1) !~ /[A-Za-z0-9]/)
				cite(src, k, p, substr(w, from))
		}
	}
}
' "$@"
