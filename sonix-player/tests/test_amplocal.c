// The OpMe envelope contract, against the real parser: the daemon prepends a
// status byte to every reply (0 ok / 1 error), and a login in flight answers
// a one-byte "poll again" marker instead of a snapshot. me_from_payload once
// demanded "state=" at [0] -- inside the status byte -- so every OpMe parse
// failed and a sign-in died at its first poll. The envelopes here are the
// bytes the daemon's response() builds, verbatim.
#include "../src/system/streaming/amplocal.c"

#include <assert.h>
#include <stdio.h>
#include <string.h>

static amplocal_me_t parse(const char *bytes, size_t len) {
	amplocal_me_t me;
	bool ok = me_from_payload((const uint8_t *)bytes, len, &me);
	assert(ok);
	return me;
}

int main(void) {
	// A signed-out snapshot, exactly as handle_me builds it.
	static const char signed_out[] =
		"\x00" "state=signed_out\napple_id=\nstorefront=jp\n";
	amplocal_me_t me = parse(signed_out, sizeof(signed_out) - 1);
	assert(!me.authenticated);
	assert(strcmp(me.state, "signed_out") == 0);
	assert(strcmp(me.storefront, "jp") == 0);

	// An authenticated one, tokens and all.
	static const char authed[] =
		"\x00" "state=authenticated\napple_id=user@example\nstorefront=jp\n"
			   "dsid=16588262770\ndev_token=eyJdev\nmusic_user_token=eyJmut\n";
	me = parse(authed, sizeof(authed) - 1);
	assert(me.authenticated);
	assert(strcmp(me.apple_id, "user@example") == 0);
	assert(strcmp(me.dsid, "16588262770") == 0);
	assert(strcmp(me.dev_token, "eyJdev") == 0);
	assert(strcmp(me.music_user_token, "eyJmut") == 0);

	// The poll-again marker: one byte in the body, the envelope's status byte
	// in front. Not a snapshot -- the caller keeps polling.
	amplocal_me_t nop;
	assert(!me_from_payload((const uint8_t *)"\x00p", 2, &nop));

	// An error envelope and a short one never parse.
	assert(!me_from_payload((const uint8_t *)"\x01login_busy", 12, &nop));
	assert(!me_from_payload((const uint8_t *)"\x00state=", 8, &nop));

	puts("amplocal envelope tests passed");
	return 0;
}
