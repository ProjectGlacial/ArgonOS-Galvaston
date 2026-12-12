/*
 * pc-mixer CARD: the playback and capture levels of a PC's sound card (pc-audio.sh, at boot).
 *
 * The kernel leaves an HD Audio codec's outputs and capture inputs muted at their lowest step; on Linux
 * a sound server or alsactl raises them. Android's audio HAL sets only the master level and does not
 * unmute ALSA capture controls, so every output and capture switch goes on and every level to its top.
 *
 * A card with a DSP (SOF) has one more switch, on the path of its DMIC microphones, and the topology
 * leaves it off (on Linux the sound card's UCM boot sequence turns it on). Only the switch goes on: the
 * topology sets that path's level itself.
 *
 * A SoundWire card (SOF with Realtek RT711 and RT1316, #162) starts with its amplifier's DAC switch off and
 * the headset microphone's capture switches off, and its Speaker and Headphone pins are switches of the
 * card (on Linux the sof-soundwire UCM profile turns them on). Those switches go on; the codecs' levels stay
 * as they come up. The amplifiers' RX Channel Select is set as the profile does.
 *
 * An ASoC board (a Steam Deck's acp5x, #283: NAU8821 headset codec, two CS35L41 speaker amplifiers named
 * Left and Right) leaves each CS35L41's "AMP Enable" switch off, and the internal microphone's pin switch
 * is a control of the card too (the board's UCM profile turns them on). Those switches go on.
 *
 * A display's sound (HDMI and DisplayPort, #283: a Steam Deck's monitor on USB-C) is made by an HD Audio
 * converter whose digital output stays disabled until the PCM's "IEC958 Playback Switch" is on: the HAL
 * opens the PCM and the frames advance, but the converter sends no audio to the display (on Linux alsactl
 * or the sound server turns the switch on). There is one switch for each display PCM, and every one goes on.
 * "pc-mixer CARD digital" sets only those switches, for the cards that have no analog output.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tinyalsa/asoundlib.h>

static const char *const OUTPUTS[] = { "Master", "Speaker", "Headphone", "PCM", "Front", "Line Out", "Bass Speaker" };
static const char *const CAPTURES[] = { "", "Mic ", "Internal Mic ", "Headset Mic " };

static int touched;

static void set_ctl(struct mixer_ctl *ctl, const char *name, int top)
{
	int value = top ? mixer_ctl_get_range_max(ctl) : 1;
	for (unsigned i = 0; i < mixer_ctl_get_num_values(ctl); i++)
		mixer_ctl_set_value(ctl, i, value);
	printf("%s = %d\n", name, value);
	touched++;
}

static void set_all(struct mixer *mixer, const char *name, int top)
{
	struct mixer_ctl *ctl = mixer_get_ctl_by_name(mixer, name);
	if (ctl)
		set_ctl(ctl, name, top);
}

static int ends_with(const char *name, const char *suffix)
{
	size_t n = strlen(name), s = strlen(suffix);
	return n >= s && !strcmp(name + n - s, suffix);
}

/*
 * A codec whose controls carry none of the usual names (a Dell with an amplifier of its own, #139) would
 * stay muted: every playback and capture switch goes on and every level to its top by suffix instead.
 * The beep generator stays as it is.
 */
static void set_by_suffix(struct mixer *mixer)
{
	for (unsigned i = 0; i < mixer_get_num_ctls(mixer); i++) {
		struct mixer_ctl *ctl = mixer_get_ctl(mixer, i);
		const char *name = mixer_ctl_get_name(ctl);
		enum mixer_ctl_type type = mixer_ctl_get_type(ctl);
		if (!name || strstr(name, "Beep"))
			continue;
		if (type == MIXER_CTL_TYPE_BOOL && (ends_with(name, "Playback Switch") || ends_with(name, "Capture Switch")))
			set_ctl(ctl, name, 0);
		else if (type == MIXER_CTL_TYPE_INT && (ends_with(name, "Playback Volume") || ends_with(name, "Capture Volume")))
			set_ctl(ctl, name, 1);
	}
}

static void set_digital(struct mixer *mixer)
{
	for (unsigned i = 0; i < mixer_get_num_ctls(mixer); i++) {
		struct mixer_ctl *ctl = mixer_get_ctl(mixer, i);
		const char *name = mixer_ctl_get_name(ctl);
		if (name && mixer_ctl_get_type(ctl) == MIXER_CTL_TYPE_BOOL && !strcmp(name, "IEC958 Playback Switch"))
			set_ctl(ctl, name, 0);
	}
}

static const char *const SOUNDWIRE_SWITCHES[] = {
	"Speaker Switch", "Headphone Switch", "Headset Mic Switch",
	" AMP Enable Switch", "Int Mic Switch",
	" DAC Switch", " DAC L Switch", " DAC R Switch", " FU0F Capture Switch", " FU1E Capture Switch",
};

static void set_soundwire(struct mixer *mixer)
{
	for (unsigned i = 0; i < mixer_get_num_ctls(mixer); i++) {
		struct mixer_ctl *ctl = mixer_get_ctl(mixer, i);
		const char *name = mixer_ctl_get_name(ctl);
		if (!name || mixer_ctl_get_type(ctl) != MIXER_CTL_TYPE_BOOL)
			continue;
		for (size_t j = 0; j < sizeof SOUNDWIRE_SWITCHES / sizeof *SOUNDWIRE_SWITCHES; j++)
			if (ends_with(name, SOUNDWIRE_SWITCHES[j]))
				set_ctl(ctl, name, 0);
	}
}

/*
 * The RT1316 amplifiers pick the channel of the stream they play (the sof-soundwire UCM profile's Speaker device
 * does it): a single amplifier plays both channels (L,R), a pair plays one channel each (L,L and R,R).
 */
static void set_amplifier_channels(struct mixer *mixer)
{
	static const char *const SELECTS[] = { "rt1316-1 RX Channel Select", "rt1316-2 RX Channel Select" };
	static const char *const SINGLE[] = { "L,R" };
	static const char *const PAIR[] = { "L,L", "R,R" };
	struct mixer_ctl *ctls[2] = { mixer_get_ctl_by_name(mixer, SELECTS[0]), mixer_get_ctl_by_name(mixer, SELECTS[1]) };
	const char *const *values = ctls[1] ? PAIR : SINGLE;
	for (int i = 0; i < 2; i++) {
		if (!ctls[i] || mixer_ctl_set_enum_by_string(ctls[i], values[i]))
			continue;
		printf("%s = %s\n", SELECTS[i], values[i]);
		touched++;
	}
}

int main(int argc, char **argv)
{
	char name[64];
	struct mixer *mixer = mixer_open(argc > 1 ? (unsigned)atoi(argv[1]) : 0);
	if (!mixer)
		return fprintf(stderr, "pc-mixer: no mixer on card %s\n", argc > 1 ? argv[1] : "0"), 1;
	if (argc > 2 && !strcmp(argv[2], "digital")) {
		set_digital(mixer);
		mixer_close(mixer);
		return 0;
	}
	for (size_t i = 0; i < sizeof OUTPUTS / sizeof *OUTPUTS; i++) {
		snprintf(name, sizeof name, "%s Playback Switch", OUTPUTS[i]);
		set_all(mixer, name, 0);
		snprintf(name, sizeof name, "%s Playback Volume", OUTPUTS[i]);
		set_all(mixer, name, 1);
	}
	for (size_t i = 0; i < sizeof CAPTURES / sizeof *CAPTURES; i++) {
		snprintf(name, sizeof name, "%sCapture Switch", CAPTURES[i]);
		set_all(mixer, name, 0);
		snprintf(name, sizeof name, "%sCapture Volume", CAPTURES[i]);
		set_all(mixer, name, 1);
	}
	set_all(mixer, "Dmic0 Capture Switch", 0);
	set_digital(mixer);
	set_soundwire(mixer);
	set_amplifier_channels(mixer);
	if (!touched)
		set_by_suffix(mixer);
	printf("%u controls\n", mixer_get_num_ctls(mixer));
	mixer_close(mixer);
	return 0;
}
