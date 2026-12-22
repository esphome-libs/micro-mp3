/* Prefixes every external symbol of the OpenCore fork with mmp3_.
 *
 * Other decoders built from OpenCore (Espressif's esp_audio_codec, for one)
 * export the same names, and a firmware holding both would not link. The
 * renames happen in the preprocessor, so the sources keep their upstream names.
 * pvmp3_audio_type_defs.h and pvmp3_polyphase_filter_window_xtensa.h include
 * this file; only preprocessor lines belong here, as assembly includes it too.
 *
 * A new non-static function or table needs a line here; the symbol_prefix test
 * fails without it.
 */
#ifndef MICRO_MP3_SYMBOL_PREFIX_H
#define MICRO_MP3_SYMBOL_PREFIX_H

#define calculate_crc mmp3_calculate_crc
#define fillMainDataBuf mmp3_fillMainDataBuf
#define getbits_crc mmp3_getbits_crc
#define huffTable_1 mmp3_huffTable_1
#define huffTable_10 mmp3_huffTable_10
#define huffTable_11 mmp3_huffTable_11
#define huffTable_12 mmp3_huffTable_12
#define huffTable_13 mmp3_huffTable_13
#define huffTable_15 mmp3_huffTable_15
#define huffTable_16 mmp3_huffTable_16
#define huffTable_2 mmp3_huffTable_2
#define huffTable_24 mmp3_huffTable_24
#define huffTable_3 mmp3_huffTable_3
#define huffTable_32 mmp3_huffTable_32
#define huffTable_33 mmp3_huffTable_33
#define huffTable_5 mmp3_huffTable_5
#define huffTable_6 mmp3_huffTable_6
#define huffTable_7 mmp3_huffTable_7
#define huffTable_8 mmp3_huffTable_8
#define huffTable_9 mmp3_huffTable_9
#define inv_sfreq mmp3_inv_sfreq
#define mp3_bitrate mmp3_mp3_bitrate
#define mp3_s_freq mmp3_mp3_s_freq
#define mp3_sfBandIndex mmp3_mp3_sfBandIndex
#define power_1_third mmp3_power_1_third
#define power_one_third mmp3_power_one_third
#define pqmfSynthWin mmp3_pqmfSynthWin
#define pvmp3_InitDecoder mmp3_pvmp3_InitDecoder
#define pvmp3_alias_reduction mmp3_pvmp3_alias_reduction
#define pvmp3_dct_16 mmp3_pvmp3_dct_16
#define pvmp3_dct_6 mmp3_pvmp3_dct_6
#define pvmp3_dct_9 mmp3_pvmp3_dct_9
#define pvmp3_decode_header mmp3_pvmp3_decode_header
#define pvmp3_decode_layer1 mmp3_pvmp3_decode_layer1
#define pvmp3_decode_layer2 mmp3_pvmp3_decode_layer2
#define pvmp3_decoderMemRequirements mmp3_pvmp3_decoderMemRequirements
#define pvmp3_dequantize_sample mmp3_pvmp3_dequantize_sample
#define pvmp3_equalizer mmp3_pvmp3_equalizer
#define pvmp3_framedecoder mmp3_pvmp3_framedecoder
#define pvmp3_free_format_bitrate mmp3_pvmp3_free_format_bitrate
#define pvmp3_get_main_data_size mmp3_pvmp3_get_main_data_size
#define pvmp3_get_scale_factors mmp3_pvmp3_get_scale_factors
#define pvmp3_get_side_info mmp3_pvmp3_get_side_info
#define pvmp3_header_sync mmp3_pvmp3_header_sync
#define pvmp3_huffman_parsing mmp3_pvmp3_huffman_parsing
#define pvmp3_imdct_synth mmp3_pvmp3_imdct_synth
#define pvmp3_layer12_bitrate mmp3_pvmp3_layer12_bitrate
#define pvmp3_layer12_frame_length mmp3_pvmp3_layer12_frame_length
#define pvmp3_mdct_18 mmp3_pvmp3_mdct_18
#define pvmp3_mdct_6 mmp3_pvmp3_mdct_6
#define pvmp3_mpeg2_get_scale_data mmp3_pvmp3_mpeg2_get_scale_data
#define pvmp3_mpeg2_get_scale_factors mmp3_pvmp3_mpeg2_get_scale_factors
#define pvmp3_mpeg2_stereo_proc mmp3_pvmp3_mpeg2_stereo_proc
#define pvmp3_normalize mmp3_pvmp3_normalize
#define pvmp3_poly_phase_synthesis_finish mmp3_pvmp3_poly_phase_synthesis_finish
#define pvmp3_poly_phase_synthesis_start mmp3_pvmp3_poly_phase_synthesis_start
#define pvmp3_poly_phase_synthesis_steps mmp3_pvmp3_poly_phase_synthesis_steps
#define pvmp3_polyphase_filter_window mmp3_pvmp3_polyphase_filter_window
#define pvmp3_polyphase_filter_window_xtensa mmp3_pvmp3_polyphase_filter_window_xtensa
#define pvmp3_reorder mmp3_pvmp3_reorder
#define pvmp3_resetDecoder mmp3_pvmp3_resetDecoder
#define pvmp3_st_intensity mmp3_pvmp3_st_intensity
#define pvmp3_st_intensity_ver2 mmp3_pvmp3_st_intensity_ver2
#define pvmp3_st_mid_side mmp3_pvmp3_st_mid_side
#define pvmp3_stepBuffer mmp3_pvmp3_stepBuffer
#define pvmp3_stereo_proc mmp3_pvmp3_stereo_proc
#define pvmp3_synthesize mmp3_pvmp3_synthesize

#endif /* MICRO_MP3_SYMBOL_PREFIX_H */
