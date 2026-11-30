#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "src/system/streaming/podcaststore.h"

static podcast_episode_t make_ep(long long id, long long feed_id, const char *title, const char *show,
								 const char *img, long published, int dur) {
	podcast_episode_t e;
	memset(&e, 0, sizeof(e));
	e.id = id;
	e.feed_id = feed_id;
	snprintf(e.title, sizeof(e.title), "%s", title);
	snprintf(e.feed_title, sizeof(e.feed_title), "%s", show);
	snprintf(e.image, sizeof(e.image), "%s", img);
	snprintf(e.enclosure, sizeof(e.enclosure), "https://cdn.example/%lld.mp3", id);
	snprintf(e.mime, sizeof(e.mime), "audio/mpeg");
	e.published = published;
	e.duration_secs = dur;
	return e;
}

int main(void) {
	char tmpl[] = "/tmp/sonix-podcast-store-XXXXXX";
	char *dir = mkdtemp(tmpl);
	assert(dir != NULL);

	podcaststore_set_root(dir);

	// 1. Episode cache put / read / freshness / chronological merge across feeds
	podcast_episode_t show_a[2] = {
		make_ep(101, 10, "Ep 43", "SINIESTRO", "https://img/a.jpg", 1700000300, 2520),
		make_ep(102, 10, "Ep 42", "SINIESTRO", "https://img/a.jpg", 1700000100, 2280),
	};
	podcast_episode_t show_b[2] = {
		make_ep(201, 20, "Tech News", "Tech & Code", "https://img/b.jpg", 1700000400, 3480),
		make_ep(202, 20, "C Tips", "Tech & Code", "https://img/b.jpg", 1700000200, 1800),
	};
	podcaststore_cache_put(10, show_a, 2);
	podcaststore_cache_put(20, show_b, 2);

	assert(podcaststore_cache_is_fresh(10, 600));
	assert(podcaststore_cache_has_feed(10));
	assert(podcaststore_cache_has_feed(20));

	podcast_episode_t got[8];
	int n = podcaststore_cache_for_feed(10, got, 8);
	assert(n == 2);
	assert(got[0].id == 101 && got[1].id == 102);

	long long feeds[2] = {10, 20};
	n = podcaststore_cache_recent(feeds, 2, got, 8);
	assert(n == 4);
	// Must be strictly sorted published DESC: 201 (400), 101 (300), 202 (200), 102 (100)
	assert(got[0].id == 201);
	assert(got[1].id == 101);
	assert(got[2].id == 202);
	assert(got[3].id == 102);

	podcaststore_cache_invalidate(10);
	assert(!podcaststore_cache_is_fresh(10, 600));
	assert(podcaststore_cache_has_feed(10)); // disk cache survives invalidation

	// 2. Playlists CRUD + batch add + dedup + duration sum + 2x2 collage covers
	long long pl1 = podcaststore_pl_create("Terror Nocturno");
	assert(pl1 > 0);
	long long pl2 = podcaststore_pl_create("Caminata Diaria");
	assert(pl2 > 0);

	podcast_episode_t batch[4] = {
		make_ep(101, 10, "Ep 43", "SINIESTRO", "https://img/a.jpg", 1700000300, 2520),
		make_ep(201, 20, "Tech News", "Tech & Code", "https://img/b.jpg", 1700000400, 3480),
		make_ep(301, 30, "Cryptid", "Leyendas", "https://img/c.jpg", 1700000500, 4500),
		make_ep(101, 10, "Ep 43 dup", "SINIESTRO", "https://img/a.jpg", 1700000300, 2520),
	};
	int added = podcaststore_pl_add_many(pl1, batch, 4);
	assert(added == 3); // duplicate episode_id 101 ignored
	assert(podcaststore_pl_contains(pl1, 101));
	assert(podcaststore_pl_contains(pl1, 301));
	assert(!podcaststore_pl_contains(pl1, 999));

	podcast_playlist_t pls[4];
	int pn = podcaststore_pl_list(pls, 4);
	assert(pn == 2);
	// Most recently created first: pl2 then pl1
	assert(pls[0].id == pl2 && pls[0].episode_count == 0);
	assert(pls[1].id == pl1 && pls[1].episode_count == 3);
	assert(pls[1].total_duration_secs == (2520 + 3480 + 4500));
	assert(pls[1].cover_count == 3);
	assert(strcmp(pls[1].covers[0], "https://img/a.jpg") == 0);
	assert(strcmp(pls[1].covers[1], "https://img/b.jpg") == 0);
	assert(strcmp(pls[1].covers[2], "https://img/c.jpg") == 0);

	assert(podcaststore_pl_rename(pl1, "Terror y Misterio"));
	podcast_playlist_t single;
	assert(podcaststore_pl_get(pl1, &single));
	assert(strcmp(single.name, "Terror y Misterio") == 0);

	assert(podcaststore_pl_remove(pl1, 201));
	assert(podcaststore_pl_get(pl1, &single));
	assert(single.episode_count == 2);
	assert(single.cover_count == 2);

	assert(podcaststore_pl_delete(pl2));
	assert(podcaststore_pl_list(pls, 4) == 1);

	// 3. Prune feed
	podcaststore_cache_prune_feed(20);
	assert(!podcaststore_cache_has_feed(20));

	podcaststore_set_root(NULL);
	printf("podcast_store_test: all assertions passed.\n");
	return 0;
}
