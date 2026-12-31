/*
 * The keyboard is used for typing a game's name, never for word prediction, but libwiiosk's Create() names the
 * console's dictionaries as a fallback, which links all nine of them (about 530 KB of the DOL). These empty
 * ones are found first, so the library's own objects are never pulled in. Nothing reads them: the keyboard
 * is created with OSK_FLAG_NO_DICTIONARY (gui_osk.cpp). Replace them if prediction is ever wanted.
 */
#include <wiiosk.h>

#define EMPTY_DICTIONARY(name) const osk_dictionary name = { "", NULL, 0, NULL, 0, NULL, 0 }

EMPTY_DICTIONARY(osk_dict_en_us);
EMPTY_DICTIONARY(osk_dict_en_gb);
EMPTY_DICTIONARY(osk_dict_de);
EMPTY_DICTIONARY(osk_dict_fr);
EMPTY_DICTIONARY(osk_dict_fr_ca);
EMPTY_DICTIONARY(osk_dict_es);
EMPTY_DICTIONARY(osk_dict_es_la);
EMPTY_DICTIONARY(osk_dict_it);
EMPTY_DICTIONARY(osk_dict_nl);
