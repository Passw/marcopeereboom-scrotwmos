/*
 * Copyright (c) 2026 Marco Peereboom <marco@peereboom.us>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#include <stddef.h>
#include <stdint.h>

#include "lib/libsession/world_mark.h"

/*
 * The words: short, concrete and far apart, so two marks are told apart
 * at a glance.  Sorted, each once; their order is the mark's, so a word
 * never moves (test_world_mark holds the list's hash).
 */
static const char *const	words[WORLD_MARK_WORDS] = {
	"acorn", "anchor", "apple", "arrow", "aspen", "atlas", "badge",
	"badger", "bagel", "banjo", "barn", "basil", "beach", "beard",
	"bell", "bench", "berry", "birch", "bison", "blade", "blimp",
	"bloom", "boat", "bolt", "bone", "book", "boot", "bowl",
	"brick", "bridge", "brook", "broom", "bucket", "bugle",
	"cabin", "cable", "cactus", "camel", "candle", "canoe",
	"canyon", "cape", "cargo", "carrot", "castle", "cedar",
	"chain", "chalk", "cherry", "chess", "chime", "cider", "cliff",
	"clock", "cloud", "clover", "coast", "cobra", "comb", "comet",
	"coral", "cork", "cotton", "crane", "crater", "crow", "crown",
	"cube", "daisy", "delta", "denim", "desk", "dingo", "dock",
	"dome", "donkey", "dove", "dragon", "drum", "dune", "eagle",
	"easel", "elbow", "elm", "ember", "emu", "engine", "fable",
	"falcon", "fern", "ferry", "fig", "flame", "flask", "flute",
	"fog", "forest", "fork", "fossil", "fox", "frost", "garlic",
	"gecko", "geyser", "ginger", "glacier", "globe", "goose",
	"grape", "gravel", "guitar", "gull", "hammer", "harbor",
	"harp", "hawk", "hazel", "heron", "hill", "honey", "hook",
	"horse", "igloo", "inlet", "iris", "island", "ivory", "jacket",
	"jade", "jaguar", "jelly", "jewel", "kayak", "kettle", "kite",
	"koala", "ladder", "lagoon", "lake", "lamp", "lantern", "lark",
	"lava", "lemon", "lilac", "lily", "lime", "llama", "lobster",
	"lotus", "lynx", "magnet", "mango", "maple", "marble",
	"meadow", "melon", "mesa", "mint", "mirror", "mitten", "moon",
	"moose", "moss", "mule", "nest", "nickel", "oak", "oasis",
	"ocean", "olive", "onion", "opal", "orbit", "orchid", "otter",
	"owl", "paddle", "panda", "parrot", "peach", "pearl", "pebble",
	"pepper", "piano", "pigeon", "pine", "planet", "plum", "pond",
	"poppy", "prism", "puffin", "pumpkin", "quail", "quartz",
	"quill", "rabbit", "radish", "raft", "rain", "raven", "reed",
	"reef", "ribbon", "river", "robin", "rocket", "rope", "rose",
	"ruby", "saddle", "salmon", "sand", "satin", "scarf", "seal",
	"shell", "shovel", "silver", "sled", "sloth", "snail",
	"sparrow", "spruce", "squid", "stone", "storm", "straw",
	"sugar", "summit", "swan", "tablet", "tiger", "timber", "toad",
	"topaz", "torch", "tower", "trout", "tulip", "tundra",
	"turtle", "valley", "velvet", "violet", "walnut", "walrus",
	"whale", "wheat", "willow", "window", "wolf", "wren", "yak",
	"zebra",
};

/*
 * The colors, none the lock's green (wl_lock.c, DOM0_FG_ARGB): red,
 * orange, yellow, cyan, blue, violet, pink, white.
 */
static const uint32_t		colours[WORLD_MARK_COLOURS] = {
	0xffff4040u, 0xffff9933u, 0xffffee44u, 0xff44eeffu,
	0xff5588ffu, 0xffbb66ffu, 0xffff66ccu, 0xffffffffu,
};

void
world_mark_from(const uint8_t b[3], struct world_mark *m)
{
	m->word[0] = b[0];
	m->word[1] = b[1];
	m->colour = b[2] % WORLD_MARK_COLOURS;
}

const char *
world_mark_word(uint8_t i)
{
	return (words[i]);
}

uint32_t
world_mark_argb(uint8_t c)
{
	return (colours[c % WORLD_MARK_COLOURS]);
}

uint64_t
world_mark_pack(const struct world_mark *m)
{
	return ((uint64_t)m->word[0] | (uint64_t)m->word[1] << 8 |
	    (uint64_t)m->colour << 16);
}

int
world_mark_unpack(uint64_t tag, struct world_mark *m)
{
	if (tag >> 16 >= WORLD_MARK_COLOURS)
		return (-1);
	m->word[0] = (uint8_t)tag;
	m->word[1] = (uint8_t)(tag >> 8);
	m->colour = (uint8_t)(tag >> 16);
	return (0);
}
