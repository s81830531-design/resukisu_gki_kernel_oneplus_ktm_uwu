/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef KTM_PIPELINE_COMMAND_H
#define KTM_PIPELINE_COMMAND_H
enum ktm_pipeline_command { KTM_PIPE_INVALID=-1, KTM_PIPE_RELEASE,
	KTM_PIPE_PAIR, KTM_PIPE_EVENT, KTM_PIPE_MASKS, KTM_PIPE_GROUP, KTM_PIPE_DELAY, KTM_PIPE_FEATURES };
static inline int ktm_pipeline_word(const char *text, const char *word)
{
	int i = 0;
	while (word[i] && text[i] == word[i])
		i++;
	return !word[i] && (!text[i] || text[i] == ' ' || text[i] == '\t') ? i : 0;
}
static inline int ktm_pipeline_parse(const char *text, unsigned long long out[29])
{
	unsigned long long next[29] = {0};
	unsigned int count = 0, needed;
	int at, command;
	if (!text || !out)
		return KTM_PIPE_INVALID;
	if ((at = ktm_pipeline_word(text, "release"))) {
		command = KTM_PIPE_RELEASE;
		needed = 0;
	} else if ((at = ktm_pipeline_word(text, "pair"))) {
		command = KTM_PIPE_PAIR;
		needed = 9;
	} else if ((at = ktm_pipeline_word(text, "event"))) {
		command = KTM_PIPE_EVENT;
		needed = 2;
	} else if ((at = ktm_pipeline_word(text, "masks"))) {
		command = KTM_PIPE_MASKS;
		needed = 5;
	} else if ((at = ktm_pipeline_word(text, "features"))) {
		command=KTM_PIPE_FEATURES;needed=2;
	} else if ((at = ktm_pipeline_word(text, "delay"))) {
		command = KTM_PIPE_DELAY;
		needed = 2;
	} else if ((at = ktm_pipeline_word(text, "group"))) {
        command = KTM_PIPE_GROUP;
        needed = 29;
	} else {
		return KTM_PIPE_INVALID;
	}
	while (text[at]) {
		unsigned long long value = 0;
		while (text[at] == ' ' || text[at] == '\t')
			at++;
		if (!text[at])
			break;
		if (count >= needed || text[at] < '0' || text[at] > '9')
			return KTM_PIPE_INVALID;
		while (text[at] >= '0' && text[at] <= '9') {
			unsigned int digit = (unsigned int)(text[at++] - '0');
			if (value > (~0ULL - digit) / 10ULL)
				return KTM_PIPE_INVALID;
			value = value * 10ULL + digit;
		}
		if (text[at] && text[at] != ' ' && text[at] != '\t')
			return KTM_PIPE_INVALID;
		next[count++] = value;
	}
	if (count != needed)
		return KTM_PIPE_INVALID;
	for (count = 0; count < 29; ++count)
		out[count] = next[count];
	return command;
}
#endif
