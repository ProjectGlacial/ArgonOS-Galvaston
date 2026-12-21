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
 * is a control of the card too (the board's UCM profile turns them on). Those switches go on, and the rest of
 * that profile is set too (#434): each amplifier's DSP takes one channel (back to ASP, mono, when the DSP's
 * firmware did not load), and the internal microphone records while no headset is in.
 *
 * A display's sound (HDMI and DisplayPort, #283: a Steam Deck's monitor on USB-C) is made by an HD Audio
 * converter whose digital output stays disabled until the PCM's "IEC958 Playback Switch" is on: the HAL
 * opens the PCM and the frames advance, but the converter sends no audio to the display (on Linux alsactl
 * or the sound server turns the switch on). There is one switch for each display PCM, and every one goes on.
 * A Bay Trail or Cherry Trail SST card (#328) also gets the DSP's route switches and the levels of its ES8316, NAU88L24, RT5640, RT5645 or RT5650.
 * "pc-mixer CARD digital" sets only those switches, for the cards that have no analog output.
 * "pc-mixer CARD jacks" follows the microphone jacks of a codec whose capture has one source at a time (#342, #387),
 * the headphone jack of an RT5645 or RT5650, whose speaker goes off while headphones are in (#431), and the headset
 * jack of a Steam Deck, whose internal microphone goes off while a headset is in.
 */
#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <sound/asound.h>
#include <tinyalsa/asoundlib.h>

static const char *const OUTPUTS[] = { "Master", "Speaker", "Headphone", "PCM", "Front", "Line Out", "Bass Speaker" };
static const char *const CAPTURES[] = { "", "Mic ", "Internal Mic ", "Headset Mic " };

static int touched;
static int hda_card;

/*
 * An HD Audio amplifier control reads and writes through the kernel's register cache, and the cache
 * skips the verb when the value it holds is the one asked for (regmap_update_bits_check in
 * snd_hdac_regmap_update_raw). When the hardware lost the value the cache still holds (#322: an ALC298's
 * speaker DAC at -95 dB while the control reads 127), writing the same value again does nothing.
 * Writing a value next to it first makes the cache change, and then the target goes out to the codec.
 * A level moves one step (a fraction of a dB), a switch flips for the length of two verbs.
 */
static int is_hda_card(unsigned card)
{
	char path[48];
	snprintf(path, sizeof path, "/proc/asound/card%u/codec#0", card);
	return access(path, F_OK) == 0;
}

static int neighbour_of(struct mixer_ctl *ctl, int value)
{
	if (mixer_ctl_get_type(ctl) == MIXER_CTL_TYPE_BOOL)
		return !value;
	return value > 0 ? value - 1 : value + 1;
}

static int is_amp_ctl(struct mixer_ctl *ctl)
{
	enum mixer_ctl_type type = mixer_ctl_get_type(ctl);
	return type == MIXER_CTL_TYPE_BOOL || type == MIXER_CTL_TYPE_INT;
}

static void write_values(struct mixer_ctl *ctl, int value)
{
	for (unsigned i = 0; i < mixer_ctl_get_num_values(ctl); i++)
		mixer_ctl_set_value(ctl, i, value);
}

static void set_value(struct mixer_ctl *ctl, const char *name, int value)
{
	if (hda_card && is_amp_ctl(ctl))
		write_values(ctl, neighbour_of(ctl, value));
	write_values(ctl, value);
	printf("%s = %d\n", name, value);
	touched++;
}

static void set_ctl(struct mixer_ctl *ctl, const char *name, int top)
{
	set_value(ctl, name, top ? mixer_ctl_get_range_max(ctl) : 1);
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

static void set_bytes(struct mixer *mixer, const char *name, const unsigned char *bytes, size_t count)
{
	struct mixer_ctl *ctl = mixer_get_ctl_by_name(mixer, name);
	if (!ctl || mixer_ctl_get_type(ctl) != MIXER_CTL_TYPE_BYTE || mixer_ctl_set_array(ctl, bytes, count))
		return;
	printf("%s = %zu bytes\n", name, count);
	touched++;
}

static int is_card(struct mixer *mixer, const char *card)
{
	const char *name = mixer_get_name(mixer);
	return name && !strcmp(name, card);
}

static int has_ctl(struct mixer *mixer, const char *name)
{
	return mixer_get_ctl_by_name(mixer, name) != NULL;
}

/*
 * Switches that a jack turns on or off, as a UCM profile's two ConflictingDevice devices do: each switch is on while
 * the jack is in (plugged 1) or while it is out (plugged 0). The switches that go off are written first, as the
 * profile disables one device before it enables the other. With no jack control every switch goes on.
 */
struct jack_output {
	const char *name;
	int plugged;
};

struct jack_outputs {
	const char *jack;	/* the BOOL control of the jack */
	const struct jack_output *outputs;
	size_t count;
};

static int is_plugged(struct mixer_ctl *jack)
{
	return mixer_ctl_get_value(jack, 0) > 0;
}

static struct mixer_ctl *jack_ctl(struct mixer *mixer, const char *name)
{
	struct mixer_ctl *jack = mixer_get_ctl_by_name(mixer, name);
	return jack && mixer_ctl_get_type(jack) == MIXER_CTL_TYPE_BOOL ? jack : NULL;
}

/* plugged: 1 the jack is in, 0 it is out, -1 no jack to tell (every switch on). */
static void set_outputs(struct mixer *mixer, const struct jack_outputs *outputs, int plugged)
{
	for (int on = 0; on < 2; on++) {
		for (size_t i = 0; i < outputs->count; i++) {
			const struct jack_output *output = &outputs->outputs[i];
			struct mixer_ctl *ctl = mixer_get_ctl_by_name(mixer, output->name);
			int value = plugged < 0 || output->plugged == plugged;
			if (ctl && value == on)
				set_value(ctl, output->name, value);
		}
	}
}

static void set_jack_outputs(struct mixer *mixer, const struct jack_outputs *outputs)
{
	struct mixer_ctl *jack = jack_ctl(mixer, outputs->jack);
	set_outputs(mixer, outputs, jack ? is_plugged(jack) : -1);
}

/*
 * The Steam Deck's acp5x card (#434), as its UCM profile sets it (AMD/acp5x: acp5x.conf BootSequence, HiFi.conf
 * verb, Speaker and Mic devices), in the profile's order. Each CS35L41 plays the slot its DSP takes: "PCM Source"
 * on ASP played ASPRX1, the left channel, on both amplifiers, and the right channel was lost. The DSP's inputs
 * come first, then the preload that loads its firmware (cirrus/cs35l41-dsp1-spk-prot-vlv1776). The profile also
 * writes "Digital Playback Volume" at 252 first, past the control's top (alsa-lib clamps it), and then at 192: only
 * the 192 is kept. The microphones follow the headset jack (ACP5X_JACK), after the sequence.
 */
static const struct { const char *name; int value; const char *item; } ACP5X_SEQUENCE[] = {
	{ "Left Analog PCM Volume", 17, NULL }, { "Right Analog PCM Volume", 17, NULL },
	{ "Left Digital PCM Volume", 870, NULL }, { "Right Digital PCM Volume", 870, NULL },
	{ "Headphone Volume", 2, NULL }, { "Digital Playback Volume", 192, NULL },
	{ "Mic Volume", 252, NULL }, { "Frontend PGA Volume", 27, NULL },
	{ "ADC Phase Switch", 1, NULL },
	{ "Left PCM Source", 0, "DSP" }, { "Right PCM Source", 0, "DSP" },
	{ "Left DSP RX1 Source", 0, "ASPRX1" }, { "Right DSP RX1 Source", 0, "ASPRX2" },
	{ "Left DSP RX2 Source", 0, "ASPRX1" }, { "Right DSP RX2 Source", 0, "ASPRX2" },
	{ "Left DSP1 Preload Switch", 1, NULL }, { "Right DSP1 Preload Switch", 1, NULL },
};

/* The NAU8821's ADC biquad filter of the HiFi verb ("BIQ Coefficients"), set after "ADC Phase Switch". */
static const unsigned char ACP5X_BIQ[] = {
	0x03, 0x5a, 0x00, 0x06, 0xfc, 0xac, 0x00, 0x00, 0xfe, 0x58,
	0x00, 0x00, 0x03, 0x50, 0x00, 0x06, 0xfe, 0x58, 0x00, 0x08,
};

/*
 * The internal microphone and the headset's record one at a time (the profile's Mic and Headset devices,
 * ConflictingDevice, JackControl "Headset Mic Jack"). On the NAU8821 "DMIC Enable" switches the ADC's input to the
 * DMIC, so with it on a headset plugged in still recorded the internal microphone. The machine driver's jack
 * ("Headset Jack", snd_soc_card_jack_new_pins) has the "Headset Mic Jack" control, in only while a headset with a
 * microphone is in; plain headphones leave the internal microphone on.
 */
static const struct jack_output ACP5X_MIC_OUTPUTS[] = {
	{ "Int Mic Switch", 0 }, { "DMIC Enable Switch", 0 },
	{ "Headset Mic Switch", 1 },
};

static const struct jack_outputs ACP5X_JACK = {
	"Headset Mic Jack", ACP5X_MIC_OUTPUTS, sizeof ACP5X_MIC_OUTPUTS / sizeof *ACP5X_MIC_OUTPUTS,
};

static void set_item(struct mixer_ctl *ctl, const char *name, const char *item)
{
	if (mixer_ctl_set_enum_by_string(ctl, item))
		return;
	printf("%s = %s\n", name, item);
	touched++;
}

static void set_acp5x(struct mixer *mixer)
{
	if (!is_card(mixer, "acp5x"))
		return;
	for (size_t i = 0; i < sizeof ACP5X_SEQUENCE / sizeof *ACP5X_SEQUENCE; i++) {
		const char *name = ACP5X_SEQUENCE[i].name;
		struct mixer_ctl *ctl = mixer_get_ctl_by_name(mixer, name);
		if (ctl && ACP5X_SEQUENCE[i].item)
			set_item(ctl, name, ACP5X_SEQUENCE[i].item);
		if (ctl && !ACP5X_SEQUENCE[i].item)
			set_value(ctl, name, ACP5X_SEQUENCE[i].value);
		if (!strcmp(name, "ADC Phase Switch"))
			set_bytes(mixer, "BIQ Coefficients", ACP5X_BIQ, sizeof ACP5X_BIQ);
	}
	set_jack_outputs(mixer, &ACP5X_JACK);
}

/*
 * The preload of each CS35L41 loads its DSP's firmware (wm_adsp2_preloader_put waits for it), and a loaded firmware
 * makes the DSP's coefficient controls ("Left DSP1 Protection ...", made a moment later by wm_adsp_ctl_work). With
 * no firmware (a file missing, a load that failed) the DSP never plays, and "PCM Source" on DSP is silence: both
 * amplifiers go back to ASP, which plays the left channel on both speakers, mono but not silent. tinyalsa reads the
 * controls only when the mixer is opened, so the card is opened again on each look.
 */
static const char *const ACP5X_AMPS[] = { "Left", "Right" };

static int is_dsp_coefficient(const char *name, const char *amp)
{
	char prefix[16], preload[32], firmware[32];
	snprintf(prefix, sizeof prefix, "%s DSP1", amp);
	snprintf(preload, sizeof preload, "%s Preload Switch", prefix);
	snprintf(firmware, sizeof firmware, "%s Firmware", prefix);
	return !strncmp(name, prefix, strlen(prefix)) && strcmp(name, preload) && strcmp(name, firmware);
}

static int has_dsp_coefficients(struct mixer *mixer, const char *amp)
{
	for (unsigned i = 0; i < mixer_get_num_ctls(mixer); i++) {
		const char *name = mixer_ctl_get_name(mixer_get_ctl(mixer, i));
		if (name && is_dsp_coefficient(name, amp))
			return 1;
	}
	return 0;
}

/* Whether both DSPs have their coefficient controls, looked for on a mixer opened now. */
static int are_dsps_loaded(unsigned card)
{
	struct mixer *mixer = mixer_open(card);
	int loaded;
	if (!mixer)
		return 0;
	loaded = has_dsp_coefficients(mixer, ACP5X_AMPS[0]) && has_dsp_coefficients(mixer, ACP5X_AMPS[1]);
	mixer_close(mixer);
	return loaded;
}

/* Waits up to 5 s for the DSPs' firmware; without it the amplifiers play from ASP. */
static void check_acp5x_dsps(struct mixer *mixer, unsigned card)
{
	if (!is_card(mixer, "acp5x") || !has_ctl(mixer, "Left DSP1 Preload Switch"))
		return;
	for (int i = 0; i < 50; i++) {
		if (are_dsps_loaded(card)) {
			printf("speaker DSP firmware loaded\n");
			return;
		}
		usleep(100 * 1000);
	}
	printf("speaker DSP did not start, PCM Source back to ASP (mono)\n");
	for (size_t i = 0; i < sizeof ACP5X_AMPS / sizeof *ACP5X_AMPS; i++) {
		char name[32];
		struct mixer_ctl *ctl;
		snprintf(name, sizeof name, "%s PCM Source", ACP5X_AMPS[i]);
		ctl = mixer_get_ctl_by_name(mixer, name);
		if (ctl)
			set_item(ctl, name, "ASP");
	}
}

/*
 * A Bay Trail or Cherry Trail board (the Atom's SST DSP with an ES8316, #328: a Chuwi Hi12) has a mixer inside
 * the DSP: the front-end PCMs reach the codec's SSP only when the media and codec_out switches are on, and
 * the kernel leaves them off, so the HAL opens PCM 0 and the kernel answers "no backend DAIs enabled". The
 * list is the bytcr UCM platform sequence (alsa-ucm-conf 2dded92, ucm2/platforms/bytcr/PlatformEnableSeq.conf),
 * with each control matched by its name. Like the profile, it runs only when the DSP's mixer exists.
 */
static const struct { const char *name; int value; } SST_ROUTES[] = {
	{ "media0_in Gain 0 Switch", 1 },
	{ "media0_in Gain 0 Volume", 0 },
	{ "media1_in Gain 0 Switch", 1 },
	{ "media1_in Gain 0 Volume", 0 },
	{ "media2_in Gain 0 Switch", 0 },
	{ "media3_in Gain 0 Switch", 1 },
	{ "media3_in Gain 0 Volume", 0 },
	{ "media0_out mix 0 media0_in Switch", 1 },
	{ "media0_out mix 0 media1_in Switch", 1 },
	{ "media0_out mix 0 media2_in Switch", 0 },
	{ "media0_out mix 0 media3_in Switch", 1 },
	{ "media1_out mix 0 media0_in Switch", 0 },
	{ "media1_out mix 0 media1_in Switch", 0 },
	{ "media1_out mix 0 media2_in Switch", 0 },
	{ "media1_out mix 0 media3_in Switch", 0 },
	{ "pcm0_in Gain 0 Switch", 1 },
	{ "pcm0_in Gain 0 Volume", 0 },
	{ "pcm1_in Gain 0 Switch", 0 },
	{ "codec_out0 mix 0 codec_in0 Switch", 0 },
	{ "codec_out0 mix 0 codec_in1 Switch", 0 },
	{ "codec_out0 mix 0 media_loop1_in Switch", 0 },
	{ "codec_out0 mix 0 media_loop2_in Switch", 0 },
	{ "codec_out0 mix 0 pcm0_in Switch", 1 },
	{ "codec_out0 mix 0 pcm1_in Switch", 0 },
	{ "codec_out0 mix 0 sprot_loop_in Switch", 0 },
	{ "codec_out0 Gain 0 Switch", 1 },
	{ "codec_out0 Gain 0 Volume", 0 },
	{ "modem_out mix 0 codec_in0 Switch", 0 },
	{ "modem_out mix 0 codec_in1 Switch", 0 },
	{ "modem_out mix 0 media_loop1_in Switch", 0 },
	{ "modem_out mix 0 media_loop2_in Switch", 0 },
	{ "modem_out mix 0 pcm0_in Switch", 1 },
	{ "modem_out mix 0 pcm1_in Switch", 0 },
	{ "modem_out mix 0 sprot_loop_in Switch", 0 },
	{ "modem_out Gain 0 Switch", 1 },
	{ "modem_out Gain 0 Volume", 0 },
	{ "codec_in0 Gain 0 Switch", 1 },
	{ "codec_in0 Gain 0 Volume", 0 },
	{ "modem_in Gain 0 Switch", 1 },
	{ "modem_in Gain 0 Volume", 0 },
	{ "pcm1_out mix 0 codec_in0 Switch", 1 },
	{ "pcm1_out mix 0 modem_in Switch", 1 },
	{ "pcm1_out mix 0 codec_in1 Switch", 0 },
	{ "pcm1_out mix 0 media_loop1_in Switch", 0 },
	{ "pcm1_out mix 0 media_loop2_in Switch", 0 },
	{ "pcm1_out mix 0 pcm0_in Switch", 0 },
	{ "pcm1_out mix 0 pcm1_in Switch", 0 },
	{ "pcm1_out mix 0 sprot_loop_in Switch", 0 },
	{ "pcm1_out Gain 0 Switch", 1 },
	{ "pcm1_out Gain 0 Volume", 0 },
	{ "codec_out1 mix 0 codec_in0 Switch", 0 },
	{ "codec_out1 mix 0 codec_in1 Switch", 0 },
	{ "codec_out1 mix 0 media_loop1_in Switch", 0 },
	{ "codec_out1 mix 0 media_loop2_in Switch", 0 },
	{ "codec_out1 mix 0 pcm0_in Switch", 0 },
	{ "codec_out1 mix 0 pcm1_in Switch", 0 },
	{ "codec_out1 mix 0 sprot_loop_in Switch", 0 },
	{ "codec_out1 Gain 0 Switch", 0 },
	{ "codec_in1 Gain 0 Switch", 0 },
	{ "media_loop1_out mix 0 codec_in0 Switch", 0 },
	{ "media_loop1_out mix 0 codec_in1 Switch", 0 },
	{ "media_loop1_out mix 0 media_loop1_in Switch", 0 },
	{ "media_loop1_out mix 0 media_loop2_in Switch", 0 },
	{ "media_loop1_out mix 0 pcm0_in Switch", 0 },
	{ "media_loop1_out mix 0 pcm1_in Switch", 0 },
	{ "media_loop1_out mix 0 sprot_loop_in Switch", 0 },
	{ "media_loop2_out mix 0 codec_in0 Switch", 0 },
	{ "media_loop2_out mix 0 codec_in1 Switch", 0 },
	{ "media_loop2_out mix 0 media_loop1_in Switch", 0 },
	{ "media_loop2_out mix 0 media_loop2_in Switch", 0 },
	{ "media_loop2_out mix 0 pcm0_in Switch", 0 },
	{ "media_loop2_out mix 0 pcm1_in Switch", 0 },
	{ "media_loop2_out mix 0 sprot_loop_in Switch", 0 },
	{ "sprot_loop_out mix 0 codec_in0 Switch", 0 },
	{ "sprot_loop_out mix 0 codec_in1 Switch", 0 },
	{ "sprot_loop_out mix 0 media_loop1_in Switch", 0 },
	{ "sprot_loop_out mix 0 media_loop2_in Switch", 0 },
	{ "sprot_loop_out mix 0 pcm0_in Switch", 0 },
	{ "sprot_loop_out mix 0 pcm1_in Switch", 0 },
	{ "sprot_loop_out mix 0 sprot_loop_in Switch", 0 },
};

static const struct { const char *name; int value; } ES8316_LEVELS[] = {
	{ "Headphone Playback Volume", 3 }, { "Headphone Mixer Volume", 11 }, { "DAC Playback Volume", 192 },
	{ "ALC Capture Switch", 0 }, { "ADC Capture Volume", 192 }, { "ADC PGA Gain Volume", 7 },
	{ "Internal Mic Switch", 1 }, { "Left Headphone Mixer Left DAC Switch", 1 },
	{ "Right Headphone Mixer Right DAC Switch", 1 },
};

/*
 * The NAU88L24 of the Cherry Trail boards (chtnau8824, #294: a Mobile Demand Flex10A) starts with its
 * speaker mixer muted and the Ext Spk switch off. alsa-ucm-conf, ucm2/codecs/nau8824 and
 * Intel/chtnau8824/HiFi.conf.
 */
static const struct { const char *name; int value; } NAU8824_LEVELS[] = {
	{ "DACL Channel Source", 0 }, { "DACR Channel Source", 1 },
	{ "Speaker Left DACL Volume", 1 }, { "Speaker Left DACR Volume", 0 },
	{ "Speaker Right DACL Volume", 0 }, { "Speaker Right DACR Volume", 1 },
	{ "Ext Spk Switch", 1 }, { "Headphone Switch", 1 },
	{ "DMIC1 Enable Switch", 0 }, { "DMIC2 Enable Switch", 0 },
	{ "DMIC3 Enable Switch", 0 }, { "DMIC4 Enable Switch", 0 },
	{ "MIC1 Volume", 14 }, { "MIC2 Volume", 14 },
	{ "ADC CH0 Select", 0 }, { "ADC CH1 Select", 0 },
	{ "Int Mic Switch", 1 }, { "Left ADC MIC Switch", 1 }, { "Right ADC MIC Switch", 1 },
};

/*
 * The RT5640 of the Bay Trail boards (bytcr-rt5640, #350: an ASUS T100TA) starts with every DAC, speaker
 * and headphone mixer switch off, so the DSP routes alone stay silent. DAC to the speaker and headphone
 * mixers, IN1 internal mic to ADC1. alsa-ucm-conf codecs/rt5640 EnableSeq, Speaker, HeadPhones and
 * IN1-InternalMic. Its loop runs after the ES8316 one, whose ADC Capture Volume of 192 is out of range here.
 */
static const struct { const char *name; int value; } RT5640_LEVELS[] = {
	{ "DAC MIXL INF1 Switch", 1 }, { "DAC MIXR INF1 Switch", 1 },
	{ "Stereo DAC MIXL DAC L1 Switch", 1 }, { "Stereo DAC MIXR DAC R1 Switch", 1 },
	{ "Stereo DAC MIXL DAC L2 Switch", 1 }, { "Stereo DAC MIXR DAC R2 Switch", 1 },
	{ "OUT MIXL DAC L1 Switch", 1 }, { "OUT MIXR DAC R1 Switch", 1 },
	{ "SPK MIXL DAC L1 Switch", 1 }, { "SPK MIXR DAC R1 Switch", 1 },
	{ "SPOL MIX SPKVOL L Switch", 1 }, { "SPOR MIX SPKVOL R Switch", 1 },
	{ "Speaker Channel Switch", 1 }, { "Speaker L Playback Switch", 1 }, { "Speaker R Playback Switch", 1 },
	{ "Speaker Playback Volume", 35 },
	{ "HPO MIX HPVOL Switch", 1 }, { "HP Channel Switch", 1 },
	{ "HP L Playback Switch", 1 }, { "HP R Playback Switch", 1 }, { "HP Playback Volume", 29 },
	{ "DAC2 Playback Switch", 1 },
	{ "Stereo ADC1 Mux", 1 /* ADC */ }, { "ADC Capture Switch", 1 }, { "ADC Capture Volume", 71 },
	{ "ADC Boost Gain", 0 }, { "IN1 Boost", 8 }, { "IN2 Boost", 1 }, { "IN3 Boost", 8 },
	{ "RECMIXL BST1 Switch", 1 }, { "RECMIXR BST1 Switch", 1 },
	{ "Stereo ADC MIXL ADC1 Switch", 1 }, { "Stereo ADC MIXR ADC1 Switch", 1 },
};

/*
 * The RT5645 and RT5650 of the Cherry Trail boards (cht-bsw-rt5645, chtrt5650, #395: a Dell Chromebook 11 3189)
 * start with the DAC routes, the output mixers and the speaker and headphone switches off. alsa-ucm-conf
 * codecs/rt5645 EnableSeq, SpeakerEnableSeq and HeadphonesEnableSeq, Intel/chtrt5650/HiFi.conf (Mic1: the
 * internal DMIC through the ADC2 path). The speaker and the headphones are set after the table, from the
 * headphone jack (RT5645_JACK). The headset microphone (IN1) is not set here.
 */
static const struct { const char *name; int value; } RT5645_LEVELS[] = {
	{ "DAC1 L Mux", 0 /* IF1 DAC */ }, { "DAC1 R Mux", 0 /* IF1 DAC */ },
	{ "DAC1 MIXL DAC1 Switch", 1 }, { "DAC1 MIXR DAC1 Switch", 1 },
	{ "Stereo DAC MIXL DAC L1 Switch", 1 }, { "Stereo DAC MIXR DAC R1 Switch", 1 },
	{ "DAC L2 Mux", 0 /* IF2 DAC */ }, { "DAC R2 Mux", 0 /* IF2 DAC */ },
	{ "Mono DAC MIXL DAC L2 Switch", 1 }, { "Mono DAC MIXR DAC R2 Switch", 1 },
	{ "DAC2 Playback Switch", 1 },
	{ "HPOVOL MIXL DAC1 Switch", 1 }, { "HPOVOL MIXR DAC1 Switch", 1 },
	{ "HPOVOL MIXL DAC2 Switch", 1 }, { "HPOVOL MIXR DAC2 Switch", 1 },
	{ "HPO MIX HPVOL Switch", 1 }, { "HPOVOL L Switch", 1 }, { "HPOVOL R Switch", 1 },
	{ "SPK MIXL DAC L1 Switch", 1 }, { "SPK MIXR DAC R1 Switch", 1 },
	{ "SPK MIXL DAC L2 Switch", 1 }, { "SPK MIXR DAC R2 Switch", 1 },
	{ "SPOL MIX SPKVOL L Switch", 1 }, { "SPOR MIX SPKVOL R Switch", 1 },
	{ "SPKVOL L Switch", 1 }, { "SPKVOL R Switch", 1 },
	{ "DAC1 Playback Volume", 77 }, { "Speaker ClassD Playback Volume", 4 },
	{ "I2S2 Func Switch", 0 }, { "RT5650 IF1 ADC Mux", 0 },
	{ "Speaker Playback Volume", 31 }, { "Headphone Playback Volume", 25 },
	{ "Stereo1 DMIC Mux", 0 }, { "Stereo1 ADC2 Mux", 1 /* DMIC */ }, { "ADC Capture Switch", 1 },
	{ "ADC Capture Volume", 55 }, { "ADC Boost Capture Volume", 0 },
	{ "Mono ADC Capture Volume", 55 }, { "Mono ADC Boost Capture Volume", 0 }, { "IN Capture Volume", 27 },
	{ "Int Mic Switch", 1 },
	{ "Sto1 ADC MIXL ADC2 Switch", 1 }, { "Sto1 ADC MIXR ADC2 Switch", 1 },
};

static int has_sst(struct mixer *mixer)
{
	for (unsigned i = 0; i < mixer_get_num_ctls(mixer); i++) {
		const char *name = mixer_ctl_get_name(mixer_get_ctl(mixer, i));
		if (name && ends_with(name, "media0_in Gain 0 Switch"))
			return 1;
	}
	return 0;
}

/*
 * The speaker and the headphones of an RT5645 or RT5650 play one at a time, as the UCM profile's Speaker and
 * Headphones devices do (Intel/chtrt5650/HiFi.conf, ConflictingDevice, JackControl "Headphone Jack"; codecs/rt5645
 * SpeakerEnableSeq and HeadphonesEnableSeq). The machine driver's jack turns only the headphone pin on and off,
 * and the speaker went on playing with headphones in (#431). The switches of the output that goes off are
 * written first, as in the profile. With no "Headphone Jack" control both outputs stay on.
 */
static const struct jack_output RT5645_OUTPUTS[] = {
	{ "Ext Spk Switch", 0 }, { "Speaker Channel Switch", 0 },
	{ "Headphone Switch", 1 }, { "Headphone Channel Switch", 1 },
};

static const struct jack_outputs RT5645_JACK = {
	"Headphone Jack", RT5645_OUTPUTS, sizeof RT5645_OUTPUTS / sizeof *RT5645_OUTPUTS,
};

static int is_rt5645(struct mixer *mixer)
{
	return has_sst(mixer) && has_ctl(mixer, "DAC1 MIXL DAC1 Switch");
}

/*
 * The RT5650's speaker equalizer of the chtrt5650 UCM verb (Intel/chtrt5650/HiFi.conf, "Speaker HWEQ"): register and
 * value pairs, 16 bits each, big-endian, ending with EQ_CTRL2 (0x00b1). The codec keeps them and writes them to its
 * registers each time the speaker powers up (rt5645_spk_event). The rest of the control stays zero.
 */
static const unsigned char RT5650_SPEAKER_HWEQ[] = {
	1, 164, 237, 135, 1, 165, 0, 0, 1, 166, 237, 135, 1, 167, 0, 0,
	1, 192, 30, 196, 1, 193, 0, 0, 1, 194, 30, 196, 1, 195, 0, 0,
	1, 196, 31, 180, 1, 197, 0, 75, 1, 198, 31, 180, 1, 199, 31, 180,
	1, 200, 0, 75, 1, 201, 31, 180, 0, 177, 51, 224,
};

/*
 * The ES8316/ES8336 levels on every card with that codec, SST (bytcht_es8316) and SOF (sof-essx8336, #458)
 * alike: after its hardware reset the codec keeps its own defaults, and pc-mixer set these levels only on SST
 * cards, so a Jasper Lake ES8336 played with whatever the reset left.
 */
static void set_es8316(struct mixer *mixer)
{
	if (!has_ctl(mixer, "Left Headphone Mixer Left DAC Switch"))
		return;
	for (unsigned i = 0; i < mixer_get_num_ctls(mixer); i++) {
		struct mixer_ctl *ctl = mixer_get_ctl(mixer, i);
		const char *name = mixer_ctl_get_name(ctl);
		if (!name)
			continue;
		for (size_t j = 0; j < sizeof ES8316_LEVELS / sizeof *ES8316_LEVELS; j++)
			if (!strcmp(name, ES8316_LEVELS[j].name))
				set_value(ctl, name, ES8316_LEVELS[j].value);
	}
}

static void set_sst(struct mixer *mixer)
{
	if (!has_sst(mixer))
		return;
	int rt5645 = is_rt5645(mixer);
	for (unsigned i = 0; i < mixer_get_num_ctls(mixer); i++) {
		struct mixer_ctl *ctl = mixer_get_ctl(mixer, i);
		const char *name = mixer_ctl_get_name(ctl);
		if (!name)
			continue;
		for (size_t j = 0; j < sizeof SST_ROUTES / sizeof *SST_ROUTES; j++)
			if (ends_with(name, SST_ROUTES[j].name))
				set_value(ctl, name, SST_ROUTES[j].value);
		for (size_t j = 0; j < sizeof NAU8824_LEVELS / sizeof *NAU8824_LEVELS; j++)
			if (!strcmp(name, NAU8824_LEVELS[j].name))
				set_value(ctl, name, NAU8824_LEVELS[j].value);
		for (size_t j = 0; !rt5645 && j < sizeof RT5640_LEVELS / sizeof *RT5640_LEVELS; j++)
			if (!strcmp(name, RT5640_LEVELS[j].name))
				set_value(ctl, name, RT5640_LEVELS[j].value);
		for (size_t j = 0; rt5645 && j < sizeof RT5645_LEVELS / sizeof *RT5645_LEVELS; j++)
			if (!strcmp(name, RT5645_LEVELS[j].name))
				set_value(ctl, name, RT5645_LEVELS[j].value);
	}
	if (rt5645 && is_card(mixer, "chtrt5650"))
		set_bytes(mixer, "Speaker HWEQ", RT5650_SPEAKER_HWEQ, sizeof RT5650_SPEAKER_HWEQ);
	if (rt5645)
		set_jack_outputs(mixer, &RT5645_JACK);
}

/*
 * A desktop codec with a front and a rear microphone jack and a line in (a Realtek ALC897, #342) records
 * through one converter, and its "Input Source" enum (Rear Mic, Front Mic, Line) picks the jack. The kernel
 * switches that source by itself only when every input is a microphone (hda_generic's auto-mic, which a line
 * in turns off), so it stayed on its first item and a microphone in the front jack recorded silence.
 * "pc-mixer CARD jacks" follows the jacks: the source becomes the microphone that is plugged in, the one plugged
 * in last when there are several (the front one when both are in at the start), and goes back to the item it
 * found when the one in use is pulled and no other is in. Each microphone item is followed through its
 * "<item> Jack" control, read on the card's control events (as HdmiAudioJackObserver does for the HDMI
 * jacks); every source enum of that name gets the item (one per capture converter). It runs until the card
 * goes away, and starts over when the card's controls are made again (a codec driver bound late). A card
 * with no such enum, or none of whose microphone items has a jack control, returns at once untouched.
 *
 * A microphone jack can have no presence detection (an ALC662's front one: Misc = NO_PRESENCE in its pin's default,
 * so the kernel makes no "Front Mic Jack"). Such an item is not followed, and the source stayed on the rear
 * microphone, which is known to be out, while a microphone in the front jack recorded silence. On a card with no
 * internal microphone, while no followed jack is in, the source becomes that item (the front one when there are
 * several). On a card with an internal microphone item ("Internal Mic") nothing changes: a jack that cannot say it
 * is in never takes the place of a microphone that is always there. "Headset Mic" is never such an item (the Realtek
 * headset mode follows it).
 *
 * "Headphone Mic" is not a microphone jack (#387: a Dell's ALC3235, a Realtek ALC293 with a headset jack). It is
 * the headphone pin used as an input, and "Headphone Mic Jack" is the headphone jack's own detection (the kernel
 * names the headphone pin's jack after that input, snd_hda_jack_add_kctls). Selecting it turns the headphone pin
 * into an input: hda_generic's hp-mic does it, and the Realtek driver's headset mode goes to MIC
 * (alc_update_headset_mode), the headphone output stops and the speakers lose their auto-mute, so sound came out of
 * the speakers and the headphones or out of neither. A headset in that jack records through "Headset Mic" (the
 * driver's HEADSET mode, where the headphone pin stays an output), so the jack selects "Headset Mic" when the enum
 * has it and is not followed when it has not; "Headphone Mic" itself is never selected.
 */
#define MAX_SELECTS 4
#define MAX_MICS 8

struct mic {
	const char *item;	/* the item whose "<item> Jack" is followed */
	const char *source;	/* the item selected when that jack is plugged in */
	struct mixer_ctl *jack;
	int plugged;
};

struct mic_jacks {
	struct mixer_ctl *selects[MAX_SELECTS];
	unsigned num_selects;
	struct mic mics[MAX_MICS];
	unsigned num_mics;
	const char *undetected;	/* the microphone item without presence detection, selected while no jack is in */
};

/* The source selected when pc-mixer started, for when no microphone is left. */
static char first_source[64];

static const char HEADPHONE_MIC[] = "Headphone Mic";
static const char HEADSET_MIC[] = "Headset Mic";

static int is_source_select(struct mixer_ctl *ctl)
{
	const char *name = mixer_ctl_get_name(ctl);
	return name && mixer_ctl_get_type(ctl) == MIXER_CTL_TYPE_ENUM &&
		(!strcmp(name, "Input Source") || !strcmp(name, "Capture Source"));
}

static int has_item(struct mixer_ctl *select, const char *item)
{
	for (unsigned i = 0; i < mixer_ctl_get_num_enums(select); i++) {
		const char *name = mixer_ctl_get_enum_string(select, i);
		if (name && !strcmp(name, item))
			return 1;
	}
	return 0;
}

/* The item to select when the jack of a microphone item is plugged in: the headphone jack's is the headset's. */
static const char *source_of(struct mixer_ctl *select, const char *item)
{
	if (strcmp(item, HEADPHONE_MIC))
		return item;
	return has_item(select, HEADSET_MIC) ? HEADSET_MIC : NULL;
}

static int is_front(const char *item)
{
	return strstr(item, "Front") != NULL;
}

static int is_internal(const char *item)
{
	return strstr(item, "Internal") || !strncmp(item, "Int ", 4);
}

/* Whether a followed jack selects the item (Headset Mic is the Headphone Mic jack's). */
static int is_followed(const struct mic_jacks *jacks, const char *item)
{
	for (unsigned i = 0; i < jacks->num_mics; i++)
		if (!strcmp(jacks->mics[i].source, item))
			return 1;
	return 0;
}

/*
 * The microphone item that has no jack control: the front one when there are several. None on a card with an
 * internal microphone, which stays the source while no jack is in.
 */
static void find_undetected_mic(struct mic_jacks *jacks)
{
	for (unsigned i = 0; i < mixer_ctl_get_num_enums(jacks->selects[0]); i++) {
		const char *item = mixer_ctl_get_enum_string(jacks->selects[0], i);
		if (!item || !strstr(item, "Mic"))
			continue;
		if (is_internal(item)) {
			jacks->undetected = NULL;
			return;
		}
		if (!strcmp(item, HEADPHONE_MIC) || !strcmp(item, HEADSET_MIC) || is_followed(jacks, item))
			continue;
		if (!jacks->undetected || (is_front(item) && !is_front(jacks->undetected)))
			jacks->undetected = item;
	}
}

static void add_mic(struct mixer *mixer, struct mic_jacks *jacks, const char *item)
{
	char name[64];
	struct mixer_ctl *jack;
	const char *source;
	if (!item || !strstr(item, "Mic") || jacks->num_mics == MAX_MICS)
		return;
	source = source_of(jacks->selects[0], item);
	snprintf(name, sizeof name, "%s Jack", item);
	jack = mixer_get_ctl_by_name(mixer, name);
	if (source && jack && mixer_ctl_get_type(jack) == MIXER_CTL_TYPE_BOOL)
		jacks->mics[jacks->num_mics++] = (struct mic){ item, source, jack, is_plugged(jack) };
}

static int find_mic_jacks(struct mixer *mixer, struct mic_jacks *jacks)
{
	memset(jacks, 0, sizeof *jacks);
	for (unsigned i = 0; i < mixer_get_num_ctls(mixer); i++) {
		struct mixer_ctl *ctl = mixer_get_ctl(mixer, i);
		if (is_source_select(ctl) && jacks->num_selects < MAX_SELECTS)
			jacks->selects[jacks->num_selects++] = ctl;
	}
	if (!jacks->num_selects)
		return 0;
	for (unsigned i = 0; i < mixer_ctl_get_num_enums(jacks->selects[0]); i++)
		add_mic(mixer, jacks, mixer_ctl_get_enum_string(jacks->selects[0], i));
	find_undetected_mic(jacks);
	return jacks->num_mics > 0;
}

static const char *selected_source(const struct mic_jacks *jacks)
{
	int value = mixer_ctl_get_value(jacks->selects[0], 0);
	return value < 0 ? NULL : mixer_ctl_get_enum_string(jacks->selects[0], (unsigned)value);
}

static void select_source(const struct mic_jacks *jacks, const char *item)
{
	const char *now = selected_source(jacks);
	if (!item || !*item || !strcmp(item, HEADPHONE_MIC) || (now && !strcmp(now, item)))
		return;
	for (unsigned i = 0; i < jacks->num_selects; i++)
		if (mixer_ctl_set_enum_by_string(jacks->selects[i], item))
			printf("%s %u: %s not set\n", mixer_ctl_get_name(jacks->selects[i]), i, item);
	printf("%s = %s\n", mixer_ctl_get_name(jacks->selects[0]), item);
}

/* The microphone to record from among those plugged in: the front one, or else the first. NULL with none. */
static const struct mic *plugged_mic(const struct mic_jacks *jacks)
{
	const struct mic *found = NULL;
	for (unsigned i = 0; i < jacks->num_mics; i++) {
		const struct mic *mic = &jacks->mics[i];
		if (!mic->plugged)
			continue;
		if (is_front(mic->item))
			return mic;
		if (!found)
			found = mic;
	}
	return found;
}

static int is_plugged_item(const struct mic_jacks *jacks, const char *item)
{
	for (unsigned i = 0; i < jacks->num_mics; i++)
		if (jacks->mics[i].plugged && !strcmp(jacks->mics[i].source, item))
			return 1;
	return 0;
}

/* With no followed jack in, the microphone item without presence detection is selected, if the card has one. */
static void select_undetected(const struct mic_jacks *jacks)
{
	if (!jacks->undetected)
		return;
	printf("no microphone jack is in: %s, which has no presence detection\n", jacks->undetected);
	select_source(jacks, jacks->undetected);
}

/*
 * The first time, a plugged-in microphone is selected (the front one when both are in), or else the microphone
 * without presence detection. After the card's controls were made again, a microphone that is still selected and
 * plugged in stays.
 */
static void select_at_start(const struct mic_jacks *jacks)
{
	const char *now = selected_source(jacks);
	const struct mic *mic = plugged_mic(jacks);
	printf("%s = %s, microphone jacks:", mixer_ctl_get_name(jacks->selects[0]), now ? now : "?");
	for (unsigned i = 0; i < jacks->num_mics; i++)
		printf(" %s %s", jacks->mics[i].item, jacks->mics[i].plugged ? "in" : "out");
	if (jacks->undetected)
		printf(", no presence detection: %s", jacks->undetected);
	printf("\n");
	if (!first_source[0]) {
		if (now)
			snprintf(first_source, sizeof first_source, "%s", now);
	} else if (now && is_plugged_item(jacks, now)) {
		return;
	}
	if (mic)
		select_source(jacks, mic->source);
	else
		select_undetected(jacks);
}

/*
 * Reads the jacks again after a control event. A microphone just plugged in is selected; when the one in use
 * was pulled out, another one still in is, or else the microphone without presence detection, or else the source
 * found at the start.
 */
static void follow_jacks(struct mic_jacks *jacks)
{
	const char *now = selected_source(jacks);
	const struct mic *newest = NULL;
	int pulled = 0;
	for (unsigned i = 0; i < jacks->num_mics; i++) {
		struct mic *mic = &jacks->mics[i];
		int plugged = is_plugged(mic->jack);
		if (plugged == mic->plugged)
			continue;
		mic->plugged = plugged;
		printf("%s Jack %s\n", mic->item, plugged ? "in" : "out");
		if (plugged && (!newest || is_front(mic->item)))
			newest = mic;
		if (!plugged && now && !strcmp(now, mic->source))
			pulled = 1;
	}
	if (!newest && pulled)
		newest = plugged_mic(jacks);
	if (newest)
		select_source(jacks, newest->source);
	else if (pulled && jacks->undetected)
		select_undetected(jacks);
	else if (pulled)
		select_source(jacks, first_source);
}

/* Whether a control event says the card's controls were removed or added (a codec driver bound again). */
static int is_controls_change(const struct ctl_event *event)
{
	unsigned mask = event->data.elem.mask;
	return event->type == SNDRV_CTL_EVENT_ELEM && (mask == SNDRV_CTL_EVENT_MASK_REMOVE || (mask & SNDRV_CTL_EVENT_MASK_ADD));
}

/*
 * A jack that switches outputs (struct jack_outputs), read on the same control events as the microphone jacks: the
 * headphone jack of an RT5645 or RT5650 picks its speaker or its headphones, and the headset jack of a Steam Deck's
 * acp5x picks the headset microphone or the internal one.
 */
struct output_jack {
	struct mixer *mixer;
	const struct jack_outputs *outputs;
	struct mixer_ctl *jack;
	int plugged;	/* -1 until the jack was read */
};

static const struct jack_outputs *jack_outputs_of(struct mixer *mixer)
{
	if (is_rt5645(mixer))
		return &RT5645_JACK;
	return is_card(mixer, "acp5x") ? &ACP5X_JACK : NULL;
}

static int find_output_jack(struct mixer *mixer, struct output_jack *output_jack)
{
	const struct jack_outputs *outputs = jack_outputs_of(mixer);
	*output_jack = (struct output_jack){ mixer, outputs, outputs ? jack_ctl(mixer, outputs->jack) : NULL, -1 };
	return output_jack->jack != NULL;
}

static void follow_output_jack(struct output_jack *output_jack)
{
	int plugged;
	if (!output_jack->jack)
		return;
	plugged = is_plugged(output_jack->jack);
	if (plugged == output_jack->plugged)
		return;
	output_jack->plugged = plugged;
	printf("%s %s\n", output_jack->outputs->jack, plugged ? "in" : "out");
	set_outputs(output_jack->mixer, output_jack->outputs, plugged);
}

/* Looks for both kinds of jacks: false when the card has neither. */
static int find_jacks(struct mixer *mixer, struct mic_jacks *jacks, struct output_jack *output_jack)
{
	int mics = find_mic_jacks(mixer, jacks);
	int outputs = find_output_jack(mixer, output_jack);
	return mics || outputs;
}

/* Follows the jacks until the card's controls change (true) or the card goes away (false). */
static int wait_for_jacks(struct mixer *mixer, struct mic_jacks *jacks, struct output_jack *output_jack)
{
	struct ctl_event event;
	while (mixer_wait_event(mixer, -1) > 0 && mixer_read_event(mixer, &event) == 0) {
		if (is_controls_change(&event))
			return 1;
		if (jacks->num_mics)
			follow_jacks(jacks);
		follow_output_jack(output_jack);
	}
	return 0;
}

/* The controls of a codec driver that binds are made one at a time: wait until none has changed for 1 s. */
static void wait_until_quiet(struct mixer *mixer)
{
	struct ctl_event event;
	while (mixer_wait_event(mixer, 1000) > 0 && mixer_read_event(mixer, &event) == 0)
		;
}

static int follow_card_jacks(unsigned card)
{
	setvbuf(stdout, NULL, _IOLBF, 0);
	for (;;) {
		struct mic_jacks jacks;
		struct output_jack output_jack;
		int changed;
		struct mixer *mixer = mixer_open(card);
		if (!mixer)
			return 1;
		if (mixer_subscribe_events(mixer, 1) < 0 || !find_jacks(mixer, &jacks, &output_jack)) {
			mixer_close(mixer);
			return 0;
		}
		if (jacks.num_mics)
			select_at_start(&jacks);
		follow_output_jack(&output_jack);
		changed = wait_for_jacks(mixer, &jacks, &output_jack);
		if (changed)
			wait_until_quiet(mixer);
		mixer_close(mixer);
		if (!changed)
			return 0;
	}
}

int main(int argc, char **argv)
{
	char name[64];
	struct mixer *mixer;
	unsigned card = argc > 1 ? (unsigned)atoi(argv[1]) : 0;
	if (argc > 2 && !strcmp(argv[2], "jacks"))
		return follow_card_jacks(card);
	mixer = mixer_open(card);
	if (!mixer)
		return fprintf(stderr, "pc-mixer: no mixer on card %s\n", argc > 1 ? argv[1] : "0"), 1;
	if (argc > 2 && !strcmp(argv[2], "digital")) {
		set_digital(mixer);
		mixer_close(mixer);
		return 0;
	}
	hda_card = is_hda_card(card);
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
	set_acp5x(mixer);
	check_acp5x_dsps(mixer, card);
	set_sst(mixer);
	set_es8316(mixer);
	if (!touched)
		set_by_suffix(mixer);
	printf("%u controls\n", mixer_get_num_ctls(mixer));
	mixer_close(mixer);
	return 0;
}
