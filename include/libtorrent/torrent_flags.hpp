/*

Copyright (c) 2017-2020, Arvid Norberg
All rights reserved.

You may use, distribute and modify this code under the terms of the BSD license,
see LICENSE file.
*/

#ifndef TORRENT_TORRENT_FLAGS_HPP
#define TORRENT_TORRENT_FLAGS_HPP

#include <cstdint>

#include "libtorrent/config.hpp"
#include "libtorrent/flags.hpp"

namespace libtorrent {

using torrent_flags_t = flags::bitfield_flag<std::uint64_t, struct torrent_flags_tag>;

namespace torrent_flags {

#if TORRENT_ABI_VERSION == 1
#include "libtorrent/aux_/disable_warnings_push.hpp"
#endif

	// If ``seed_mode`` is set, libtorrent will assume that all files
	// are present for this torrent and that they all match the hashes in
	// the torrent file. Each time a peer requests to download a block,
	// the piece is verified against the hash, unless it has been verified
	// already. If a hash fails, the torrent will automatically leave the
	// seed mode and recheck all the files. The use case for this mode is
	// if a torrent is created and seeded, or if the user already know
	// that the files are complete, this is a way to avoid the initial
	// file checks, and significantly reduce the startup time.
	//
	// Setting ``seed_mode`` on a torrent without metadata (a
	// .torrent file) is a no-op and will be ignored.
	//
	// It is not possible to *set* the ``seed_mode`` flag on a torrent after it has
	// been added to a session. It is possible to *clear* it though.
	constexpr torrent_flags_t seed_mode = 0_bit;

	// If ``upload_mode`` is set, the torrent will be initialized in
	// upload-mode, which means it will not make any piece requests. This
	// state is typically entered on disk I/O errors, and if the torrent
	// is also auto managed, it will be taken out of this state
	// periodically (see ``settings_pack::optimistic_disk_retry``).
	//
	// This mode can be used to avoid race conditions when
	// adjusting priorities of pieces before allowing the torrent to start
	// downloading.
	//
	// If the torrent is auto-managed (``auto_managed``), the torrent
	// will eventually be taken out of upload-mode, regardless of how it
	// got there. If it's important to manually control when the torrent
	// leaves upload mode, don't make it auto managed.
	constexpr torrent_flags_t upload_mode = 1_bit;

	// determines if the torrent should be added in *share mode* or not.
	// Share mode indicates that we are not interested in downloading the
	// torrent, but merely want to improve our share ratio (i.e. increase
	// it). A torrent started in share mode will do its best to never
	// download more than it uploads to the swarm. If the swarm does not
	// have enough demand for upload capacity, the torrent will not
	// download anything. This mode is intended to be safe to add any
	// number of torrents to, without manual screening, without the risk
	// of downloading more than is uploaded.
	//
	// A torrent in share mode sets the priority to all pieces to 0,
	// except for the pieces that are downloaded, when pieces are decided
	// to be downloaded. This affects the progress bar, which might be set
	// to "100% finished" most of the time. Do not change file or piece
	// priorities for torrents in share mode, it will make it not work.
	//
	// The share mode has one setting, the share ratio target, see
	// ``settings_pack::share_mode_target`` for more info.
	constexpr torrent_flags_t share_mode = 2_bit;

	// determines if the IP filter should apply to this torrent or not. By
	// default all torrents are subject to filtering by the IP filter
	// (i.e. this flag is set by default). This is useful if certain
	// torrents needs to be exempt for some reason, being an auto-update
	// torrent for instance.
	constexpr torrent_flags_t apply_ip_filter = 3_bit;

	// specifies whether or not the torrent is paused. i.e. it won't connect to the tracker or any of the peers
	// until it's resumed. Note that a paused torrent that also has the
	// auto_managed flag set can be started at any time by libtorrent's queuing
	// logic. See queuing_.
	constexpr torrent_flags_t paused = 4_bit;

	// If the torrent is auto-managed (``auto_managed``), the torrent
	// may be resumed at any point, regardless of how it paused. If it's
	// important to manually control when the torrent is paused and
	// resumed, don't make it auto managed.
	//
	// If ``auto_managed`` is set, the torrent will be queued,
	// started and seeded automatically by libtorrent. When this is set,
	// the torrent should also be started as paused. The default queue
	// order is the order the torrents were added. They are all downloaded
	// in that order. For more details, see queuing_.
	constexpr torrent_flags_t auto_managed = 5_bit;

	// used in add_torrent_params to indicate that it's an error to attempt
	// to add a torrent that's already in the session. If it's not considered an
	// error, a handle to the existing torrent is returned.
	// This flag is not saved by write_resume_data(), since it is only meant for
	// adding torrents.
	constexpr torrent_flags_t duplicate_is_error = 6_bit;

	// on by default and means that this torrent will be part of state
	// updates when calling post_torrent_updates().
	// This flag is not saved by write_resume_data().
	constexpr torrent_flags_t update_subscribe = 7_bit;

	// sets the torrent into super seeding/initial seeding mode. If the torrent
	// is not a seed, this flag has no effect.
	constexpr torrent_flags_t super_seeding = 8_bit;

	// sets the sequential download state for the torrent. In this mode the
	// piece picker will pick pieces with low index numbers before pieces with
	// high indices. The actual pieces that are picked depend on other factors
	// still, such as which pieces a peer has and whether it is in parole mode
	// or "prefer whole pieces"-mode. Sequential mode is not ideal for streaming
	// media. For that, see set_piece_deadline() instead.
	constexpr torrent_flags_t sequential_download = 9_bit;

	// When this flag is set, the torrent will *force stop* whenever it
	// transitions from a non-data-transferring state into a data-transferring
	// state (referred to as being ready to download or seed). This is useful
	// for torrents that should not start downloading or seeding yet, but want
	// to be made ready to do so. A torrent may need to have its files checked
	// for instance, so it needs to be started and possibly queued for checking
	// (auto-managed and started) but as soon as it's done, it should be
	// stopped.
	//
	// *Force stopped* means auto-managed is set to false and it's paused. As
	// if the auto_manages flag is cleared and the paused flag is set on the torrent.
	//
	// Note that the torrent may transition into a downloading state while
	// setting this flag, and since the logic is edge triggered you may
	// miss the edge. To avoid this race, if the torrent already is in a
	// downloading state when this call is made, it will trigger the
	// stop-when-ready immediately.
	//
	// When the stop-when-ready logic fires, the flag is cleared. Any
	// subsequent transitions between downloading and non-downloading states
	// will not be affected, until this flag is set again.
	//
	// The behavior is more robust when setting this flag as part of adding
	// the torrent. See add_torrent_params.
	//
	// The stop-when-ready flag fixes the inherent race condition of waiting
	// for the state_changed_alert and then call pause(). The download/seeding
	// will most likely start in between posting the alert and receiving the
	// call to pause.
	//
	// A downloading state is one where peers are being connected. Which means
	// just downloading the metadata via the ``ut_metadata`` extension counts
	// as a downloading state. In order to stop a torrent once the metadata
	// has been downloaded, instead set all file priorities to dont_download
	constexpr torrent_flags_t stop_when_ready = 10_bit;

#if TORRENT_ABI_VERSION < 4
	// when this flag is set, the tracker list in the add_torrent_params
	// object override any trackers from the torrent file. If the flag is
	// not set, the trackers from the add_torrent_params object will be
	// added to the list of trackers used by the torrent.
	// This flag is set by read_resume_data() if there are trackers present in
	// the resume data file. This effectively makes the trackers saved in the
	// resume data take precedence over the original trackers. This includes if
	// there's an empty list of trackers, to support the case where they were
	// explicitly removed in the previous session.
	// This flag is not saved by write_resume_data()
	TORRENT_DEPRECATED constexpr torrent_flags_t override_trackers = 11_bit;
#endif

	// hidden
	// this is used for the transition away from storing trackers in torrent_info
	constexpr torrent_flags_t deprecated_override_trackers = 11_bit;

#if TORRENT_ABI_VERSION < 4
	// If this flag is set, the web seeds from the add_torrent_params
	// object will override any web seeds in the torrent file. If it's not
	// set, web seeds in the add_torrent_params object will be added to the
	// list of web seeds used by the torrent.
	// This flag is set by read_resume_data() if there are web seeds present in
	// the resume data file. This effectively makes the web seeds saved in the
	// resume data take precedence over the original ones. This includes if
	// there's an empty list of web seeds, to support the case where they were
	// explicitly removed in the previous session.
	// This flag is not saved by write_resume_data()
	TORRENT_DEPRECATED constexpr torrent_flags_t override_web_seeds = 12_bit;
#endif

	// hidden
	// this is used for the transition away from storing web seeds in torrent_info
	constexpr torrent_flags_t deprecated_override_web_seeds = 12_bit;

	// if this flag is set (which it is by default) the torrent will be
	// considered needing to save its resume data immediately, in the
	// category if_metadata_changed. See resume_data_flags_t and
	// save_resume_data() for details.
	//
	// This flag is input-only and not preserved in the torrent nor saved by
	// write_resume_data(), since it represents an ephemeral state of a running
	// torrent. It's currently only used when adding a new torrent.
	constexpr torrent_flags_t need_save_resume = 13_bit;

#if TORRENT_ABI_VERSION == 1
	// indicates that this torrent should never be unloaded from RAM, even
	// if unloading torrents are allowed in general. Setting this makes
	// the torrent exempt from loading/unloading management.
	TORRENT_DEPRECATED constexpr torrent_flags_t pinned = 14_bit;

	// If ``override_resume_data`` is set, flags set for this torrent
	// in this ``add_torrent_params`` object will take precedence over
	// whatever states are saved in the resume data. For instance, the
	// ``paused``, ``auto_managed``, ``sequential_download``, ``seed_mode``,
	// ``super_seeding``, ``max_uploads``, ``max_connections``,
	// ``upload_limit`` and ``download_limit`` are all affected by this
	// flag. The intention of this flag is to have any field in
	// add_torrent_params configuring the torrent override the corresponding
	// configuration from the resume file, with the one exception of save
	// resume data, which has its own flag (for historic reasons).
	// "file_priorities" and "save_path" are not affected by this flag.
	TORRENT_DEPRECATED constexpr torrent_flags_t override_resume_data = 15_bit;

	// defaults to on and specifies whether tracker URLs loaded from
	// resume data should be added to the trackers in the torrent or
	// replace the trackers. When replacing trackers (i.e. this flag is not
	// set), any trackers passed in via add_torrent_params are also
	// replaced by any trackers in the resume data. The default behavior is
	// to have the resume data override the .torrent file _and_ the
	// trackers added in add_torrent_params.
	TORRENT_DEPRECATED constexpr torrent_flags_t merge_resume_trackers = 16_bit;

	// if this flag is set, the save path from the resume data file, if
	// present, is honored. This defaults to not being set, in which
	// case the save_path specified in add_torrent_params is always used.
	TORRENT_DEPRECATED constexpr torrent_flags_t use_resume_save_path = 17_bit;

	// defaults to on and specifies whether web seed URLs loaded from
	// resume data should be added to the ones in the torrent file or
	// replace them. No distinction is made between the two different kinds
	// of web seeds (`BEP 17`_ and `BEP 19`_). When replacing web seeds
	// (i.e. when this flag is not set), any web seeds passed in via
	// add_torrent_params are also replaced. The default behavior is to
	// have any web seeds in the resume data take precedence over whatever
	// is passed in here as well as the .torrent file.
	TORRENT_DEPRECATED constexpr torrent_flags_t merge_resume_http_seeds = 18_bit;
#endif

	// set this flag to disable DHT for this torrent. This lets you have the DHT
	// enabled for the whole client, and still have specific torrents not
	// participating in it. i.e. not announcing to the DHT nor picking up peers
	// from it.
	constexpr torrent_flags_t disable_dht = 19_bit;

	// set this flag to disable local service discovery for this torrent.
	constexpr torrent_flags_t disable_lsd = 20_bit;

	// set this flag to disable peer exchange for this torrent.
	constexpr torrent_flags_t disable_pex = 21_bit;

	// if this flag is set, the resume data will be assumed to be correct
	// without validating it against any files on disk. This may be used when
	// restoring a session by loading resume data from disk. It will save time
	// and also delay any hard disk errors until files are actually needed. If
	// the resume data cannot be trusted, or if a torrent is added for the first
	// time to some save path that may already have some of the files, this flag
	// should not be set.
	constexpr torrent_flags_t no_verify_files = 22_bit;

	// default all file priorities to dont_download. This is useful for adding
	// magnet links where the number of files is unknown, but the
	// file_priorities is still set for some files. Any file not covered by
	// the file_priorities list will be set to normal download priority,
	// unless this flag is set, in which case they will be set to 0
	// (dont_download).
	constexpr torrent_flags_t default_dont_download = 23_bit;

	// marks the torrent as an "i2p torrent". It is used to decide which
	// peers are allowed when neither allow_i2p_peers nor
	// allow_clearnet_peers is set.
	// In that case, an i2p torrent only uses i2p peers, unless the
	// allow_i2p_mixed setting is enabled, and a torrent without this flag
	// uses both i2p and clearnet peers (i2p peers when the session is
	// configured with a SAM connection, e.g. from incoming i2p connections,
	// i2p_pex and i2p trackers added after the torrent). See the warning
	// under allow_i2p_peers about mixing i2p and clearnet peers in one
	// session.
	//
	// To control which peers a torrent may use, prefer setting
	// allow_i2p_peers and allow_clearnet_peers, which take precedence over
	// this flag and allow_i2p_mixed.
	//
	// Changing this flag on a running torrent does not disconnect or remove
	// peers that are already connected or in the peer list. Whether the
	// ut_pex and i2p_pex extensions are enabled, and whether the DHT nodes
	// from the .torrent file are pinged, is decided when the torrent is added.
	//
	// This flag is set automatically when adding a torrent that has at least
	// one tracker whose hostname ends with .i2p. It's also set by
	// parse_magnet_uri(), load_torrent_file() and friends, and
	// read_resume_data() if the tracker list contains such URL.
	constexpr torrent_flags_t i2p_torrent = 24_bit;

	// For hybrid (v1+v2) torrents, skip SHA-1 (v1) piece hash validation and
	// only verify SHA-256 (v2) hashes. Saves CPU and disk I/O by avoiding the
	// read-back required to compute v1 hashes for incomplete pieces, when v2
	// validation alone is sufficient. Has no effect on v1-only or v2-only
	// torrents. Cannot be changed after the torrent is added.
	constexpr torrent_flags_t disable_v1_hashes = 25_bit;

	// allow_i2p_peers and allow_clearnet_peers select which networks the
	// torrent may use to find and connect to peers. Clearnet covers
	// everything that isn't i2p: TCP, uTP, WebRTC, web seeds, the DHT, local
	// service discovery and non-i2p trackers.
	//
	// ========= ============== ============================================
	// i2p       clearnet       peers
	// ========= ============== ============================================
	// not set   not set        determined by i2p_torrent and allow_i2p_mixed
	// set       not set        i2p only
	// not set   set            clearnet only
	// set       set            both i2p and clearnet (mixed)
	// ========= ============== ============================================
	//
	// When neither flag is set (the default), an i2p torrent (see
	// i2p_torrent) only uses i2p peers, unless the allow_i2p_mixed setting
	// is enabled. Other torrents use both i2p and clearnet peers. When either
	// flag is set, the flags take precedence over i2p_torrent and
	// allow_i2p_mixed. Mixing i2p and clearnet peers requires setting both
	// flags.
	//
	// These flags cannot be changed after the torrent is added. To change
	// them, remove the torrent and add it back with the new flags (and its
	// resume data).
	//
	// .. warning::
	// 	All torrents in a session share a single i2p destination. A torrent
	// 	that uses both i2p and clearnet peers lets its trackers and peers
	// 	link the session's IP address to that destination, which also
	// 	removes the anonymity of every i2p-only torrent in the session.
	// 	This includes torrents that aren't i2p torrents and have neither
	// 	flag set, when the session is configured with a SAM connection. To
	// 	keep i2p torrents anonymous, run them in a separate session from
	// 	torrents that use clearnet peers.
	//
	constexpr torrent_flags_t allow_i2p_peers = 26_bit;
	constexpr torrent_flags_t allow_clearnet_peers = 27_bit;

	// all torrent flags combined. Can conveniently be used when creating masks
	// for flags
	constexpr torrent_flags_t all = torrent_flags_t::all();

	// internal
	// the union of all user-visible torrent flag bits. Used internally as a
	// mask to filter user-supplied flag values (so any high bits reserved for
	// engine-internal state cannot be set or read through the public API), and
	// to filter the torrent state before it is exposed back to the user.
	constexpr torrent_flags_t public_flags = torrent_flags::seed_mode | torrent_flags::upload_mode
		| torrent_flags::share_mode | torrent_flags::apply_ip_filter | torrent_flags::paused
		| torrent_flags::auto_managed | torrent_flags::duplicate_is_error
		| torrent_flags::update_subscribe | torrent_flags::super_seeding
		| torrent_flags::sequential_download | torrent_flags::stop_when_ready
		| torrent_flags::need_save_resume | torrent_flags::disable_dht | torrent_flags::disable_lsd
		| torrent_flags::disable_pex | torrent_flags::no_verify_files
		| torrent_flags::default_dont_download | torrent_flags::i2p_torrent
		| torrent_flags::disable_v1_hashes | torrent_flags::allow_i2p_peers
		| torrent_flags::allow_clearnet_peers
#if TORRENT_ABI_VERSION == 1
		| torrent_flags::override_trackers | torrent_flags::override_web_seeds
		| torrent_flags::pinned | torrent_flags::override_resume_data
		| torrent_flags::merge_resume_trackers | torrent_flags::use_resume_save_path
		| torrent_flags::merge_resume_http_seeds
#endif
		;

	// internal
	constexpr torrent_flags_t default_flags =
		torrent_flags::update_subscribe
		| torrent_flags::auto_managed
		| torrent_flags::paused
		| torrent_flags::apply_ip_filter
		| torrent_flags::need_save_resume
#if TORRENT_ABI_VERSION == 1
		| torrent_flags::pinned
		| torrent_flags::merge_resume_http_seeds
		| torrent_flags::merge_resume_trackers
#endif
		;

	// internal
	constexpr torrent_flags_t input_only_flags = torrent_flags::need_save_resume
		| torrent_flags::duplicate_is_error | torrent_flags::default_dont_download
#if TORRENT_ABI_VERSION == 1
		| torrent_flags::override_trackers | torrent_flags::override_web_seeds
		| torrent_flags::pinned | torrent_flags::override_resume_data
		| torrent_flags::merge_resume_trackers | torrent_flags::use_resume_save_path
		| torrent_flags::merge_resume_http_seeds
#endif
		;

#if TORRENT_ABI_VERSION == 1
#include "libtorrent/aux_/disable_warnings_pop.hpp"
#endif

} // torrent_flags
} // libtorrent

#endif

