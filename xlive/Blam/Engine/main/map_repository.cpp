#include "stdafx.h"
#include "map_repository.h"

#include "bitmaps/bitmap_group.h"
#include "tag_files/tag_loader/tag_injection.h"
#include "cache/cache_files.h"
#include "interface/signal_slot.h"
#include "interface/user_interface_memory.h"
#include "memory/data.h"
#include "multithreading/synchronization.h"
#include "scenario/scenario_definitions.h"
#include "shell/shell.h"
#include "tag_files/files.h"
#include "text/unicode.h"
#include "main/levels.h"
#include "main/level_definitions.h"
#include "main/main_game.h"
#include "game/game.h"
#include "game/game_globals.h"
#include "game/game_options.h"
#include "game/player_constants.h"
#include "interface/user_interface.h"
#include "interface/user_interface_controller.h"
#include "interface/user_interface_errors.h"
#include "interface/user_interface_networking.h"
#include "networking/logic/network_life_cycle.h"

#include <algorithm>

/* prototypes */

static int32 get_directory_path_from_id(e_directory_id id, LPCWSTR pMore, LPWSTR pszPath, bool is_folder);

static bool open_cache_header(const wchar_t* file_path, void* cache_header_ptr, HANDLE* map_handle);

static void __cdecl close_cache_header(HANDLE* map_handle);

static bool __cdecl validate_and_read_custom_map_data(s_custom_map_entry* custom_map_entry);

static void digsite_custom_maps_synchronize(c_map_manager* manager);


void map_repository_apply_sapien_patches(void)
{
	NopFill(Memory::GetAddress(0x31FB3E), 52);	// Prevent "m_map_count < k_maximum_number_of_multiplayer_maps" assert from triggering
	return;
}

#pragma region 50 map limit removal

// TODO: consider replacing this implementation with a linked list

const wchar_t* custom_map_cache_filename_client = L".h2mdat";

static s_custom_map_entry* get_custom_map_entry_list_from_header(s_custom_map_file_cache_header* header)
{
	return (s_custom_map_entry*)((uint8*)header + sizeof(s_custom_map_file_cache_header));
}

c_map_manager* map_manager_get()
{
	c_map_manager* custom_map_manager = Memory::GetAddress<c_map_manager*>(0x482D70, 0x4A70D8);
	return custom_map_manager;
}

const wchar_t* get_custom_map_folder_path()
{
	return map_manager_get()->m_custom_maps_folder_path;
}

void c_map_manager::load_data(void)
{
	map_repository_load();
	return;
}

void c_map_manager::map_synchronize_process(bool async)
{
	INVOKE_TYPE(0x4D31F, 0x0, void(__thiscall*)(c_map_manager*, bool), this, async);
	return;
}

void c_map_manager::create_custom_map_data_directory()
{
	auto p__create_custom_map_data_directory = Memory::GetAddressRelative<void(__cdecl*)()>(0x4C1FD4, 0x48F715);
	p__create_custom_map_data_directory();
}


CLASS_HOOK_DECLARE_LABEL(c_custom_map_manager__mark_all_cached_maps_for_deletion, c_map_manager::mark_all_cached_maps_for_deletion);
void __thiscall c_map_manager::mark_all_cached_maps_for_deletion()
{
	c_critical_section_scope lock(m_lock);

	if (m_new_custom_map_entry_list_buffer == nullptr)
	{
		return;
	}

	for (uint16 i = 0; i < m_map_count; i++)
		m_new_custom_map_entry_list_buffer[i].entry_marked_for_deletion = true;

}

CLASS_HOOK_DECLARE_LABEL(c_custom_map_manager__remove_marked_for_deletion, c_map_manager::remove_marked_for_deletion);
bool __thiscall c_map_manager::remove_marked_for_deletion()
{
	c_critical_section_scope lock(m_lock);

	// runs at the end of the custom maps folder scan: DIGSITE maps come from the digsite_maps folder instead
	digsite_custom_maps_synchronize(this);

	bool maps_removed = false;
	uint16 map_count_before_remove = m_map_count;

	for (uint16 i = 0; i < m_map_count; )
	{
		if (m_new_custom_map_entry_list_buffer[i].entry_marked_for_deletion)
		{
			remove_entry_by_index(i);
		}
		else
		{
			i++;
		}
	}

	maps_removed = map_count_before_remove > m_map_count;
	return maps_removed;
}

bool c_map_manager::read_custom_map_data_cache_from_file(const utf8* path, 
	s_custom_map_file_cache_header* custom_map_data_header, 
	uint32 custom_map_data_cache_buffer_size
)
{
	s_file_reference cache_file;

	bool success = false;
	bool invalid_file = false;
	e_file_open_error open_file_error_code;

	file_reference_create_from_path(&cache_file, path, false);
	e_file_open_flags flags = (e_file_open_flags)(_file_open_sequential_scan_bit | _permission_read_bit);

	// ### TODO FIXME clean this up
	uint32 entry_count = 0;
	s_custom_map_entry* entry_list = get_custom_map_entry_list_from_header(custom_map_data_header);

	do 
	{
		if (!file_open(&cache_file, flags, &open_file_error_code))
		{
			LOG_TRACE_GAME("{} - failed to open custom map data cache file!",
				__FUNCTION__);

			break;
		}

		// first we read the header
		if (!file_read(&cache_file, sizeof(s_custom_map_file_cache_header), true, custom_map_data_header))
		{
			invalid_file = true;
			LOG_TRACE_GAME("{} - failed to read custom map data cache file header!",
				__FUNCTION__);

			break;
		}

		if (custom_map_data_header->signature != custom_map_cache_signature)
		{
			LOG_TRACE_GAME("{} - invalid custom map data cache file signature! deleting file if possible, name is reserved!",
				__FUNCTION__);

			invalid_file = true;
			break;
		}

		if (custom_map_data_header->version != k_custom_map_data_cache_header_version)
		{
			LOG_TRACE_GAME("{} - custom map data cache file header version mismatch! deleting file if possible",
				__FUNCTION__);

			invalid_file = true;
			break;
		}

		entry_count = custom_map_data_header->entry_count;
		if (entry_count > k_maximum_number_of_custom_multiplayer_maps_new)
		{
			LOG_TRACE_GAME("{} - custom map data cache file exceeds new map limit size, {} > max: {}",
				__FUNCTION__,
				entry_count,
				k_maximum_number_of_custom_multiplayer_maps_new);

			break;
		}

		// if signature matches, read the cache contents
		uint32 file_custom_map_entries_size = entry_count * sizeof(s_custom_map_entry);

		if (!file_read(&cache_file, file_custom_map_entries_size, true, entry_list))
		{
			LOG_TRACE_GAME("{} - failed reading custom map data cache file!",
				__FUNCTION__);

			break;
		}

		// clear unused custom map entries
		size_t remaining_size = custom_map_data_cache_buffer_size - sizeof(s_custom_map_file_cache_header) - file_custom_map_entries_size;
		csmemset((uint8*)entry_list + file_custom_map_entries_size, 0, remaining_size);
		success = true;

	} while (0);

	if (open_file_error_code == _file_open_error_success)
	{
		file_close(&cache_file);
		if (invalid_file)
			file_delete(&cache_file);
	}

	if (success)
	{
		LOG_TRACE_GAME("loaded custom map paths: ");
		for (uint32 i = 0; i < entry_count; i++)
		{
			LOG_TRACE_GAME(L"	custom map path: {}", entry_list[i].file_path);
		}
	}

	return success;
}

bool c_map_manager::write_custom_map_data_cache_to_file(const utf8* path, s_custom_map_file_cache_header* custom_map_data_cache)
{
	s_file_reference cache_file;

	bool success = false;
	e_file_open_error open_file_error_code = _file_open_error_unknown;

	file_reference_create_from_path(&cache_file, path, false);
	bool create_file_success = file_create(&cache_file);

	do 
	{
		if (!file_open(&cache_file, _permission_write_bit, &open_file_error_code))
		{
			LOG_ERROR_GAME("{} - failed to open custom map cache file, error code: {}", __FUNCTION__, (uint32)open_file_error_code);

			break;
		}

		file_set_hidden(&cache_file, true);
		
		uint32 size_to_write = sizeof(s_custom_map_file_cache_header) + sizeof(s_custom_map_entry) * custom_map_data_cache->entry_count;

		if (!file_write(&cache_file, size_to_write, custom_map_data_cache))
		{
			LOG_ERROR_GAME("{} - failed to write custom map cache to file!",
				__FUNCTION__);

			break;
		}

		LOG_TRACE_GAME("{} - saved custom map data cache, map count: {}, write size: {}",
			__FUNCTION__, custom_map_data_cache->entry_count, size_to_write);

		if (!file_set_eof(&cache_file, cache_file.api_result))
		{
			LOG_ERROR_GAME("{} - failed to set custom map cache file size!",
				__FUNCTION__);

			break;
		}

		success = true;

	} while (0);


	if (open_file_error_code == _file_open_error_success)
	{
		file_close(&cache_file);
	}
	else if (!create_file_success && open_file_error_code == _file_open_error_not_found)
	{
		LOG_ERROR_GAME("{} - failed to create custom map data cache while file not present!", __FUNCTION__);
	}

	return success;
}

CLASS_HOOK_DECLARE_LABEL(c_custom_map_manager__save_custom_map_data, c_map_manager::save_custom_map_data);
void __thiscall c_map_manager::save_custom_map_data()
{
	wchar_t path_wide[MAX_PATH];
	char path_multibyte[MAX_PATH];
	bool custom_map_data_path_available = false;

	c_critical_section_scope lock(m_lock);

	s_custom_map_file_cache_header* custom_map_data_to_save = m_custom_map_file_data_cache;

	custom_map_data_to_save->signature = custom_map_cache_signature;
	custom_map_data_to_save->entry_count = m_map_count;
	custom_map_data_to_save->index_of_last_previewed_bitmap = m_index_of_last_previewed_bitmap;

	if (get_directory_path_from_id(e_directory_id::_custom_map_data_dir, L"\0", path_wide, true))
	{
		custom_map_data_path_available = true;
		ustrncat(path_wide, custom_map_cache_filename_client, NUMBEROF(path_wide));
	}

	if (!custom_map_data_path_available
		|| !WideCharToMultiByte(CP_UTF8, 0, path_wide, -1, path_multibyte, MAX_PATH, 0, 0)
		|| !write_custom_map_data_cache_to_file(path_multibyte, custom_map_data_to_save))
	{
		LOG_ERROR_GAME("{} - failed to save custom map data cache!", __FUNCTION__);
	}
}

void c_map_manager::load_map_data_cache_from_file_cache(s_custom_map_file_cache_header* custom_map_file_cache)
{

}

CLASS_HOOK_DECLARE_LABEL(c_custom_map_manager__load_custom_map_data_cache, c_map_manager::map_repository_load);
void __thiscall c_map_manager::map_repository_load()
{
	//typedef void(__thiscall* cache_custom_map_file_image_preview)(c_map_manager* thisx);
	//auto p_cache_custom_map_file_image_previews = Memory::GetAddress<cache_custom_map_file_image_preview>(0x4CC30, 0x41501);
	//return p_cache_custom_map_file_image_previews(this);

	c_critical_section_scope lock(m_lock);

	wchar_t path_wide[MAX_PATH];
	char path_multibyte[MAX_PATH];
	bool custom_map_data_path_available = false;

	uint32 map_file_cache_buffer_size = sizeof(s_custom_map_file_cache_header) + sizeof(s_custom_map_entry) * k_maximum_number_of_custom_multiplayer_maps_new;
	s_custom_map_file_cache_header* custom_map_cache_file_header = (s_custom_map_file_cache_header*)new char[map_file_cache_buffer_size];

	// first create the custom map data directory (if not created already)
	create_custom_map_data_directory();

	if (get_directory_path_from_id(e_directory_id::_custom_map_data_dir, L"\0", path_wide, true))
	{
		custom_map_data_path_available = true;
		ustrncat(path_wide, custom_map_cache_filename_client, NUMBEROF(path_wide));
	}

	if (!custom_map_data_path_available
		|| !WideCharToMultiByte(CP_UTF8, 0, path_wide, -1, path_multibyte, MAX_PATH, 0, 0)
		|| !read_custom_map_data_cache_from_file(path_multibyte, custom_map_cache_file_header, map_file_cache_buffer_size))
	{
		// if we fail clear the buffer
		csmemset(custom_map_cache_file_header, 0, map_file_cache_buffer_size);
		custom_map_cache_file_header->signature = custom_map_cache_signature;
		custom_map_cache_file_header->version = k_custom_map_data_cache_header_version;

		LOG_ERROR_GAME("{} - failed to read custom map data cache!", 
			__FUNCTION__);
	}

	//load_map_data_cache_from_file_cache(custom_map_cache_file_header);

	if (m_custom_map_file_data_cache != nullptr)
		delete[] m_custom_map_file_data_cache;

	this->m_custom_map_file_data_cache = custom_map_cache_file_header;
	this->m_map_count = (uint16)custom_map_cache_file_header->entry_count;
	this->m_new_custom_map_entry_list_buffer	
		= get_custom_map_entry_list_from_header(custom_map_cache_file_header);

	this->m_index_of_last_previewed_bitmap = custom_map_cache_file_header->index_of_last_previewed_bitmap;
}

CLASS_HOOK_DECLARE_LABEL(c_custom_map_manager__start_custom_map_sync, c_map_manager::start_map_synchronize);
void __thiscall c_map_manager::start_map_synchronize(void)
{
	INVOKE_TYPE(0x4D021, 0x419B5, void(__thiscall*)(c_map_manager*), this);
	return;
}

uint32 __thiscall c_map_manager::get_custom_map_list_ids(s_secure_map_id* out_ids, uint32 out_ids_count)
{
	c_critical_section_scope lock(m_lock);
	for (uint16 i = 0; i < m_map_count; i++)
	{
		m_new_custom_map_entry_list_buffer[i].entry_marked_for_deletion = false;
		if (out_ids != nullptr
			&& out_ids_count != 0)
		{
			if (i < out_ids_count)
			{
				csmemcpy(out_ids[i].hash, m_new_custom_map_entry_list_buffer[i].hash, k_sha256_hash_size_bytes);
				ustrncpy(out_ids[i].map_name, m_new_custom_map_entry_list_buffer[i].map_name, k_custom_map_name_length);
			}
		}
	}

	uint32 map_count = this->m_map_count;
	return map_count;
}

CLASS_HOOK_DECLARE_LABEL(c_custom_map_manager__get_custom_map_list_ids_by_map_name, c_map_manager::get_custom_map_list_ids_by_map_name);
uint32 __thiscall c_map_manager::get_custom_map_list_ids_by_map_name(const wchar_t* map_name, s_secure_map_id* out_ids, uint32 out_ids_count)
{
	c_critical_section_scope lock(m_lock);

	uint32 matching_count_found = 0;

	// used by dedicated server
	for (uint16 i = 0; i < m_map_count; i++)
	{
		if (!_wcsnicmp(m_new_custom_map_entry_list_buffer[i].map_name, map_name, k_custom_map_name_length))
		{
			m_new_custom_map_entry_list_buffer[i].entry_marked_for_deletion = false;
			if (out_ids != nullptr
				&& out_ids_count != 0)
			{
				if (matching_count_found < out_ids_count)
				{
					csmemcpy(out_ids[matching_count_found].hash, m_new_custom_map_entry_list_buffer[i].hash, k_sha256_hash_size_bytes);
					ustrncpy(out_ids[matching_count_found].map_name, m_new_custom_map_entry_list_buffer[i].map_name, k_custom_map_name_length);
				}
			}

			matching_count_found++;
		}
	}

	return matching_count_found;
}

// TODO de-duplicate custom map entry matching code
// because just for 1 line of code we re-write same code over and over

CLASS_HOOK_DECLARE_LABEL(c_custom_map_manager__find_matching_entries_by_file_path, c_map_manager::find_matching_entries_by_file_path);
uint32 __thiscall c_map_manager::find_matching_entries_by_file_path(const wchar_t* file_path, s_custom_map_entry** out_custom_map_entries, uint32 out_custom_map_entries_count)
{
	c_critical_section_scope lock(m_lock);

	if (m_new_custom_map_entry_list_buffer == nullptr
		|| file_path == nullptr)
	{
		return 0;
	}

	uint32 matching_count_found = 0;

	for (uint16 i = 0; i < m_map_count; i++)
	{
		if (!_wcsnicmp(m_new_custom_map_entry_list_buffer[i].file_path, file_path, k_map_file_path_size))
		{
			m_new_custom_map_entry_list_buffer[i].entry_marked_for_deletion = false;
			if (out_custom_map_entries)
			{
				if (matching_count_found < out_custom_map_entries_count)
					out_custom_map_entries[matching_count_found] = &m_new_custom_map_entry_list_buffer[i];
			}

			matching_count_found++;
		}
	}
	return matching_count_found;
}

uint32 __thiscall c_map_manager::find_matching_entries_by_sha256_hash(const BYTE* hash, s_custom_map_entry** out_custom_map_entries, uint32 out_custom_map_entries_count)
{
	c_critical_section_scope lock(m_lock);

	if (m_new_custom_map_entry_list_buffer == nullptr
		|| hash == nullptr)
	{
		return 0;
	}

	uint32 matching_count_found = 0;

	for (uint16 i = 0; i < m_map_count; i++)
	{
		if (!memcmp(m_new_custom_map_entry_list_buffer[i].hash, hash, k_sha256_hash_size_bytes))
		{
			m_new_custom_map_entry_list_buffer[i].entry_marked_for_deletion = false;
			if (out_custom_map_entries)
			{
				if (matching_count_found < out_custom_map_entries_count)
					out_custom_map_entries[matching_count_found] = &m_new_custom_map_entry_list_buffer[i];
			}

			matching_count_found++;
		}
	}
	return matching_count_found;
}

CLASS_HOOK_DECLARE_LABEL(c_custom_map_manager__find_matching_entries_by_map_name_and_hash, c_map_manager::find_matching_entries_by_map_name_and_hash);
uint32 __thiscall c_map_manager::find_matching_entries_by_map_name_and_hash(const wchar_t* map_name, const BYTE* sha256_hash, s_custom_map_entry** out_custom_map_entries, uint32 out_custom_map_entries_count)
{
	c_critical_section_scope lock(m_lock);
	if (m_new_custom_map_entry_list_buffer == nullptr
		|| map_name == nullptr)
	{
		return 0;
	}

	uint32 matching_count_found = 0;

	for (uint16 i = 0; i < m_map_count; i++)
	{
		if (!memcmp(m_new_custom_map_entry_list_buffer[i].hash, sha256_hash, k_sha256_hash_size_bytes) && !_wcsnicmp(m_new_custom_map_entry_list_buffer[i].map_name, map_name, k_custom_map_name_length))
		{
			m_new_custom_map_entry_list_buffer[i].entry_marked_for_deletion = false;
			if (out_custom_map_entries)
			{
				if (matching_count_found < out_custom_map_entries_count)
					out_custom_map_entries[matching_count_found] = &m_new_custom_map_entry_list_buffer[i];
			}

			matching_count_found++;
		}
	}
	return matching_count_found;
}

uint32 __thiscall c_map_manager::find_matching_entries_by_map_name(const wchar_t* map_name, s_custom_map_entry** out_custom_map_entries, uint32 out_custom_map_entries_count)
{
	c_critical_section_scope lock(m_lock);

	if (m_new_custom_map_entry_list_buffer == nullptr
		|| map_name == nullptr)
	{
		return 0;
	}

	uint32 matching_count_found = 0;

	for (uint16 i = 0; i < m_map_count; i++)
	{
		if (!_wcsnicmp(m_new_custom_map_entry_list_buffer[i].map_name, map_name, k_custom_map_name_length))
		{
			m_new_custom_map_entry_list_buffer[i].entry_marked_for_deletion = false;
			if (out_custom_map_entries)
			{
				if (matching_count_found < out_custom_map_entries_count)
					out_custom_map_entries[matching_count_found] = &m_new_custom_map_entry_list_buffer[i];
			}

			matching_count_found++;
		}
	}

	return matching_count_found;
}

CLASS_HOOK_DECLARE_LABEL(c_custom_map_manager__get_entry_by_id, c_map_manager::get_entry_by_id);
bool __thiscall c_map_manager::get_entry_by_id(const s_secure_map_id* custom_map_id, s_custom_map_entry** out_entry)
{
	// custom_scenario_test_map_name_instead_of_hash
	if (shell_command_line_flag_is_set(_shell_command_line_flag_custom_map_entry_test_map_name_instead_of_hash))
		return find_matching_entries_by_map_name(custom_map_id->map_name, out_entry, 1) != 0;
	else
		return find_matching_entries_by_sha256_hash(custom_map_id->hash, out_entry, 1) != 0;
}

bool __thiscall c_map_manager::entry_is_duplicate(const s_custom_map_entry* entry)
{
	c_critical_section_scope lock(m_lock);

	bool duplicate = false;

	if (find_matching_entries_by_file_path(entry->file_path, 0, 0) > 0u
		|| find_matching_entries_by_map_name_and_hash(entry->map_name, entry->hash, 0, 0) > 0u)
	{
		duplicate = true;
	}

	return duplicate;
}

bool __thiscall c_map_manager::validate_entry_data(const s_custom_map_entry* entries, uint32 count)
{
	typedef bool(__thiscall* validate_entry_data_t)(c_map_manager*, const s_custom_map_entry* entry, uint32 count);
	auto p_validate_entry_data = Memory::GetAddressRelative<validate_entry_data_t>(0x4C1E01, 0x48F542);
	return p_validate_entry_data(this, entries, count * sizeof(s_custom_map_entry));
}

void __thiscall c_map_manager::remove_entry_by_index(uint16 idx)
{
	// check if the element to be deleted is the last one
	// if so just memset to 0
	if (idx == m_map_count - 1)
	{
		csmemset(&m_new_custom_map_entry_list_buffer[idx], 0, sizeof(s_custom_map_entry));
	}
	else
	{
		// otherwise just move the memory from the next element to last in the now empty entry
		// TODO: consider replacing this implementation with a linked list
		// this might get very expensive
		// but it shouldn't execute too many times
		csmemmove(&m_new_custom_map_entry_list_buffer[idx], &m_new_custom_map_entry_list_buffer[idx + 1], (m_map_count - 1 - idx) * sizeof(s_custom_map_entry));
	}

	m_map_count--;
}

bool __thiscall c_map_manager::remove_entries_matching_file_path(const s_custom_map_entry* entry)
{
	c_critical_section_scope lock(m_lock);

	bool removed = false;
	for (uint16 i = 0; i < m_map_count; )
	{
		if (!_wcsnicmp(m_new_custom_map_entry_list_buffer[i].file_path, entry->file_path, k_map_file_path_size))
		{
			removed = true;
			remove_entry_by_index(i);
		}
		else
		{
			i++;
		}
	}

	return removed;
}

bool __thiscall c_map_manager::remove_duplicates_by_map_name_and_hash(const s_custom_map_entry* entry)
{
	c_critical_section_scope lock(m_lock);

	bool removed = false;
	for (uint16 i = 0; i < m_map_count; i++)
	{
		if (!memcmp(m_new_custom_map_entry_list_buffer[i].hash, entry->hash, k_sha256_hash_size_bytes) 
			&& !_wcsnicmp(m_new_custom_map_entry_list_buffer[i].map_name, entry->map_name, k_custom_map_name_length))
		{
			//LOG_TRACE_GAME(L"{} - removed: {} from cache matching cached entry: map name: {} map path: {}",
				//__FUNCTIONW__, entry->file_path, new_custom_map_entries_buffer[i].map_name, new_custom_map_entries_buffer[i].file_path);
			remove_entry_by_index(i);
			removed = true;
		}
	}

	return removed;
}

CLASS_HOOK_DECLARE_LABEL(c_custom_map_manager__delete_single_entry, c_map_manager::delete_single_entry);
bool __thiscall c_map_manager::delete_single_entry(const s_custom_map_entry* entry)
{
	c_critical_section_scope lock(m_lock);

	bool removed = false;

	for (uint16 i = 0; i < m_map_count; i++)
	{
		if (!memcmp(&m_new_custom_map_entry_list_buffer[i], entry, sizeof(s_custom_map_entry)))
		{
			remove_entry_by_index(i);
			removed = true;
			break;
		}
	}

	return removed;
}

CLASS_HOOK_DECLARE_LABEL(c_custom_map_manager__add_entry, c_map_manager::add_entry);
bool __thiscall c_map_manager::add_entry(const s_custom_map_entry* entry)
{
	c_critical_section_scope lock(m_lock);

	bool success = true;

	if (m_map_count < k_maximum_number_of_custom_multiplayer_maps_new && validate_entry_data(entry, 1) && !entry_is_duplicate(entry))
	{
		csmemcpy(&m_new_custom_map_entry_list_buffer[m_map_count++], entry, sizeof(s_custom_map_entry));
	}
	else
	{
		success = false;
	}

	return success;
}

CLASS_HOOK_DECLARE_LABEL(c_custom_map_manager__remove_duplicates_and_add_entry, c_map_manager::remove_duplicates_and_add_entry);
bool __thiscall c_map_manager::remove_duplicates_and_add_entry(const s_custom_map_entry* entry)
{
	remove_entries_matching_file_path(entry);
	remove_duplicates_by_map_name_and_hash(entry);
	return add_entry(entry);
}

// compared to the other function
// this reads the file and populates the map entry datas
CLASS_HOOK_DECLARE_LABEL(c_custom_map_manager__remove_duplicates_write_entry_data_and_add, c_map_manager::remove_duplicates_write_entry_data_and_add);
bool __thiscall c_map_manager::remove_duplicates_write_entry_data_and_add(s_custom_map_entry* entry)
{
	remove_entries_matching_file_path(entry);
	remove_duplicates_by_map_name_and_hash(entry);

	typedef bool(__thiscall* read_map_data_and_add_entry_t)(c_map_manager*, s_custom_map_entry* entry);
	auto p_read_map_data_and_add_entry = Memory::GetAddressRelative<read_map_data_and_add_entry_t>(0x44CC35);

	return p_read_map_data_and_add_entry(this, entry);
}

bool __thiscall c_map_manager::add_custom_map_entry_by_map_file_path(const std::wstring& file_path)
{
	return add_custom_map_entry_by_map_file_path(file_path.c_str());
}

bool __thiscall c_map_manager::add_custom_map_entry_by_map_file_path(const wchar_t* file_path)
{
	s_custom_map_entry custom_map_new_entry;
	ZeroMemory(&custom_map_new_entry, sizeof(s_custom_map_entry));

	wcscpy_s(custom_map_new_entry.file_path, k_map_file_path_size, file_path);

	bool map_loaded = false;
	if (validate_and_read_custom_map_data(&custom_map_new_entry)) {

		if (remove_duplicates_write_entry_data_and_add(&custom_map_new_entry)) {
			map_loaded = true;
		}
	}

	return map_loaded;
}

CLASS_HOOK_DECLARE_LABEL(c_custom_map_manager__initialize, c_map_manager::initialize);
void __thiscall c_map_manager::initialize()
{
	m_index_of_last_previewed_bitmap = 0;
	m_map_count = 0;
	m_lock = new CRITICAL_SECTION;
	InitializeCriticalSection(m_lock);
}

// atexit
CLASS_HOOK_DECLARE_LABEL(c_custom_map_manager__cleanup, c_map_manager::cleanup);
void __thiscall c_map_manager::cleanup()
{
	m_new_custom_map_entry_list_buffer = nullptr;
	if (m_custom_map_file_data_cache)
		delete[] m_custom_map_file_data_cache;

	m_custom_map_file_data_cache = nullptr;

	DeleteCriticalSection(m_lock);
	delete m_lock;
}

static __declspec(naked) void jmp_get_entry_by_id() 
{ 
	CLASS_HOOK_JMP(c_custom_map_manager__get_entry_by_id, c_map_manager::get_entry_by_id);
}
static __declspec(naked) void jmp_load_custom_map_data_cache()
{
	CLASS_HOOK_JMP(c_custom_map_manager__load_custom_map_data_cache, c_map_manager::map_repository_load);
}
static __declspec(naked) void jmp_start_custom_map_sync()
{
	CLASS_HOOK_JMP(c_custom_map_manager__start_custom_map_sync, c_map_manager::start_map_synchronize);
}
static __declspec(naked) void jmp_mark_all_cached_maps_for_deletion()
{
	CLASS_HOOK_JMP(c_custom_map_manager__mark_all_cached_maps_for_deletion, c_map_manager::mark_all_cached_maps_for_deletion);
}
static __declspec(naked) void jmp_find_matching_entries_by_file_path()
{
	CLASS_HOOK_JMP(c_custom_map_manager__find_matching_entries_by_file_path, c_map_manager::find_matching_entries_by_file_path);
}
static __declspec(naked) void jmp_find_matching_entries_by_map_name_and_hash()
{
	CLASS_HOOK_JMP(c_custom_map_manager__find_matching_entries_by_map_name_and_hash, c_map_manager::find_matching_entries_by_map_name_and_hash);
}
static __declspec(naked) void jmp_delete_single_entry()
{
	CLASS_HOOK_JMP(c_custom_map_manager__delete_single_entry, c_map_manager::delete_single_entry);
}
static __declspec(naked) void jmp_remove_duplicates_and_add_entry()
{
	CLASS_HOOK_JMP(c_custom_map_manager__remove_duplicates_and_add_entry, c_map_manager::remove_duplicates_and_add_entry);
}
static __declspec(naked) void jmp_save_custom_map_data()
{
	CLASS_HOOK_JMP(c_custom_map_manager__save_custom_map_data, c_map_manager::save_custom_map_data);
}
static __declspec(naked) void jmp_remove_marked_for_deletion()
{
	CLASS_HOOK_JMP(c_custom_map_manager__remove_marked_for_deletion, c_map_manager::remove_marked_for_deletion);
}
static __declspec(naked) void jmp_add_entry()
{
	CLASS_HOOK_JMP(c_custom_map_manager__add_entry, c_map_manager::add_entry);
}
static __declspec(naked) void jmp_remove_duplicates_write_entry_data_and_add()
{
	CLASS_HOOK_JMP(c_custom_map_manager__remove_duplicates_write_entry_data_and_add, c_map_manager::remove_duplicates_write_entry_data_and_add);
}
static __declspec(naked) void jmp_cleanup()
{
	CLASS_HOOK_JMP(c_custom_map_manager__cleanup, c_map_manager::cleanup);
}
static __declspec(naked) void jmp_initialize()
{
	CLASS_HOOK_JMP(c_custom_map_manager__initialize, c_map_manager::initialize);
}
static __declspec(naked) void jmp_get_custom_map_list_ids_by_map_name()
{
	CLASS_HOOK_JMP(c_custom_map_manager__get_custom_map_list_ids_by_map_name, c_map_manager::get_custom_map_list_ids_by_map_name);
}

/* DIGSITE map selection tab (LAN edition) */

// The custom game map select screen has a DEFAULT tab (built-in levels from mainmenu.map) and a CUSTOM tab (map files
// from the custom maps folder). Two more tabs come between them, EXCAVATED then DIGSITE (EXCAVATED is the DIGSITE map
// files of k_excavated_list_order):
//  - built-in levels sorted after Tombstone move from DEFAULT to DIGSITE
//  - the custom map files listed below move from CUSTOM to DIGSITE
// DIGSITE reuses the CUSTOM list widget. Built-in levels in it are stored as an s_secure_map_id with a marker in place
// of the SHA-256 hash, and are selected the same way the DEFAULT tab selects them.

// custom map files (name without .map) listed under DIGSITE instead of CUSTOM
static const wchar_t* const k_digsite_custom_map_files[] =
{
	L"03_ascension",
	L"03_burial_mounds",
	L"03_colossus",
	L"03_headlong",
	L"03_lockout",
	L"03_midship",
	L"03_waterworks",
	L"artery",
	L"cloud_city",
	L"earth_ark",
	L"evergreen",
	L"fourth_station",
	L"gauntlet",
	L"grotto",
	L"missile_beach",
	L"overboard",
	L"shaft",
	L"soccer",
	L"solitude",
	L"sunken_chamber",
	L"arcology",
	L"arcology_playground",
	L"bloodgulch_test",
	L"m1_assault",
	L"m1_defense",
	L"m1_exploration",
	L"earthcity_e3",
	L"permafrost",
	L"alphamoon",
	L"backwoods",
	L"06_convergence",
	// were built-in levels (still in the mainmenu.map level list, which gives their name, description and picture)
	L"anchor_point",
	L"convergence",
	L"convict",
	L"timberland",
	L"rodentia",
	L"forerunner_sample",
	L"covenant_sample",
	L"human_sample",
	L"example",
};

// preview pictures of the DIGSITE map files, stored in preview bitmap tags that the LAN edition mainmenu.map doesn't otherwise use
struct s_digsite_custom_map_preview
{
	const wchar_t* map_file_name;
	const char* bitmap_tag_name;
	int16 bitmap_index;
};

static const s_digsite_custom_map_preview k_digsite_custom_map_previews[] =
{
	{ L"03_ascension",     "ui\\code_global_bitmaps\\multiplayer35", 0 },
	{ L"03_burial_mounds", "ui\\code_global_bitmaps\\multiplayer36", 0 },
	{ L"03_colossus",      "ui\\code_global_bitmaps\\multiplayer37", 0 },
	{ L"03_headlong",      "ui\\code_global_bitmaps\\multiplayer38", 0 },
	{ L"03_lockout",       "ui\\code_global_bitmaps\\multiplayer39", 0 },
	{ L"03_midship",       "ui\\code_global_bitmaps\\multiplayer40", 0 },
	{ L"03_waterworks",    "ui\\code_global_bitmaps\\multiplayer41", 0 },
	{ L"artery",           "ui\\code_global_bitmaps\\multiplayer42", 0 },
	{ L"cloud_city",       "ui\\code_global_bitmaps\\multiplayer43", 0 },
	{ L"earth_ark",        "ui\\code_global_bitmaps\\campaign19", 0 },
	{ L"evergreen",        "ui\\code_global_bitmaps\\multiplayer44", 0 },
	{ L"fourth_station",   "ui\\code_global_bitmaps\\multiplayer45", 0 },
	{ L"gauntlet",         "ui\\code_global_bitmaps\\multiplayer46", 0 },
	{ L"grotto",           "ui\\code_global_bitmaps\\multiplayer47", 0 },
	{ L"missile_beach",    "ui\\code_global_bitmaps\\multiplayer48", 0 },
	{ L"overboard",        "ui\\code_global_bitmaps\\multiplayer32", 0 },
	{ L"shaft",            "ui\\code_global_bitmaps\\campaign15", 0 },
	{ L"soccer",           "ui\\code_global_bitmaps\\campaign16", 0 },
	{ L"solitude",         "ui\\code_global_bitmaps\\campaign17", 0 },
	{ L"sunken_chamber",   "ui\\code_global_bitmaps\\campaign18", 0 },
	// these six share one tag that holds six bitmaps
	{ L"arcology",         "ui\\code_global_bitmaps\\multiplayer49", 0 },
	{ L"bloodgulch_test",  "ui\\code_global_bitmaps\\multiplayer49", 1 },
	{ L"m1_assault",       "ui\\code_global_bitmaps\\multiplayer49", 2 },
	{ L"m1_defense",       "ui\\code_global_bitmaps\\multiplayer49", 3 },
	{ L"m1_exploration",   "ui\\code_global_bitmaps\\multiplayer49", 4 },
	{ L"earthcity_e3",     "ui\\code_global_bitmaps\\multiplayer49", 5 },
	// bitmaps 6 and up are added to the tag when the main menu loads, see digsite_apply_patches_on_map_load
	{ L"permafrost",       "ui\\code_global_bitmaps\\multiplayer49", 6 },
	{ L"alphamoon",        "ui\\code_global_bitmaps\\multiplayer49", 7 },
	// extra picture 13: the concept art of Mombasa's arcology
	{ L"arcology_playground", "ui\\code_global_bitmaps\\multiplayer49", 19 },
	// extra pictures 14 and 15: screenshots of the maps
	{ L"backwoods",        "ui\\code_global_bitmaps\\multiplayer49", 20 },
	{ L"06_convergence",   "ui\\code_global_bitmaps\\multiplayer49", 21 },
};

// names and descriptions of DIGSITE map files, shown in place of the map file's own (nullptr keeps the map's own)
struct s_digsite_custom_map_description
{
	const wchar_t* map_file_name;
	const wchar_t* name;
	const wchar_t* description;
};

static const s_digsite_custom_map_description k_digsite_custom_map_descriptions[] =
{
	{ L"permafrost", nullptr,       L"Bundle up!" },
	{ L"alphamoon",  L"Alpha Moon", nullptr },
	{ L"backwoods",  L"Backwoods",  L"Private property." },
	{ L"06_convergence", L"06 Convergence", L"It's all coming together." },
};

static void custom_map_file_get_name(const wchar_t* file_path, wchar_t* out_name, size_t out_name_count);
static bool digsite_map_file_names_match(const wchar_t* a, const wchar_t* b);

static const s_digsite_custom_map_description* digsite_custom_map_get_description(const wchar_t* file_path)
{
	wchar_t file_name[MAX_PATH];
	custom_map_file_get_name(file_path, file_name, NUMBEROF(file_name));
	for (const s_digsite_custom_map_description& entry : k_digsite_custom_map_descriptions)
	{
		if (digsite_map_file_names_match(file_name, entry.map_file_name))
		{
			return &entry;
		}
	}
	return nullptr;
}

// multiplayer49 holds its previews in a block moved into the meta padding of the LAN edition mainmenu.map, which has room
// for 6; the rest are appended here at map load. The map stores a table where the tag's own one-bitmap block was
// (tag + 0x50), each picture 440x414 like bitmap 0 (unless another bitmap's, see below):
//  - 'DGXP', count, then count x (raw data offset, raw data size): 13 pictures
//  - 'DGX2', count, then count x (raw data offset / 0x200: 3 bytes, raw data size: 3 bytes): 18 pictures
#define k_digsite_extra_preview_tag "ui\\code_global_bitmaps\\multiplayer49"
#define k_digsite_extra_preview_bitmaps_in_map 6
#define k_digsite_extra_preview_table_offset 0x50
#define k_digsite_extra_preview_table_magic 'PXGD'	// "DGXP" in the file
#define k_digsite_extra_preview_table_magic_v2 '2XGD'	// "DGX2" in the file
#define k_digsite_extra_preview_max_count_v1 13		// what fits in the 0x74 bytes
#define k_digsite_extra_preview_max_count 18
// the extra pictures that are another bitmap's (A8R8G8B8, like the bitmap's first): appended to it at map load
struct s_digsite_extra_picture_target
{
	const char* tag_name;
	uint32 first_extra;		// in the extra pictures table
	uint32 count;
	int32 stock_count;		// the bitmap's own (only added to a bitmap that has just these)
	int16 width;
	int16 height;
};
static const s_digsite_extra_picture_target k_digsite_extra_picture_targets[] =
{
	{ "ui\\screens\\game_shell\\4way_multiplayer_signin\\controller_signin", 7, 1, 3, 174, 142 },
	{ "ui\\screens\\game_shell\\settings_screen\\player_profile\\thumbsticks", 8, 1, 2, 512, 512 },
	{ "ui\\screens\\game_shell\\settings_screen\\player_profile\\button_config", 9, 1, 2, 512, 512 },
	{ "ui\\screens\\game_shell\\settings_screen\\player_profile\\edit_profile", 10, 3, 6, 512, 512 },
};

void digsite_apply_patches_on_map_load(void)
{
	const datum preview_tag = tag_loaded(_tag_group_bitmap, k_digsite_extra_preview_tag);
	if (preview_tag == NONE)
	{
		return;
	}

	bitmap_group* group = bitmap_group_get(preview_tag);
	if (group->bitmaps.count != k_digsite_extra_preview_bitmaps_in_map)
	{
		return;
	}

	const uint32* table = (const uint32*)((const uint8*)group + k_digsite_extra_preview_table_offset);
	const uint32 count = table[1];
	const bool table_v2 = table[0] == (uint32)k_digsite_extra_preview_table_magic_v2;
	if ((table[0] != k_digsite_extra_preview_table_magic && !table_v2)
		|| count == 0
		|| count > (uint32)(table_v2 ? k_digsite_extra_preview_max_count : k_digsite_extra_preview_max_count_v1))
	{
		// mainmenu.map without extra previews
		return;
	}

	// copy the table first: extending the block doesn't move the tag, but keep it simple
	uint32 raw[k_digsite_extra_preview_max_count][2];
	for (uint32 i = 0; i < count; i++)
	{
		if (table_v2)
		{
			const uint8* entry = (const uint8*)&table[2] + 6 * i;
			raw[i][0] = ((uint32)entry[0] | ((uint32)entry[1] << 8) | ((uint32)entry[2] << 16)) << 9;
			raw[i][1] = (uint32)entry[3] | ((uint32)entry[4] << 8) | ((uint32)entry[5] << 16);
		}
		else
		{
			raw[i][0] = table[2 + 2 * i];
			raw[i][1] = table[3 + 2 * i];
		}
	}

	tag_injection_extend_block(&group->bitmaps, sizeof(bitmap_data), count);
	const bitmap_data* first = TAG_BLOCK_GET_ELEMENT((s_tag_block*)&group->bitmaps, 0, bitmap_data);
	for (uint32 i = 0; i < count; i++)
	{
		uint8* bitmap = (uint8*)TAG_BLOCK_GET_ELEMENT((s_tag_block*)&group->bitmaps, k_digsite_extra_preview_bitmaps_in_map + i, bitmap_data);
		csmemcpy(bitmap, first, sizeof(bitmap_data));
		*(uint32*)(bitmap + 0x1C) = raw[i][0];	// level of detail 0 raw data offset
		*(uint32*)(bitmap + 0x34) = raw[i][1];	// level of detail 0 raw data size
		// start unloaded like in the map file: bitmap 0 may already be loaded, and its "loaded" flag (more_flags 0x2)
		// with the runtime data cleared made the game use a null pointer (halo2.exe+0x265A18)
		bitmap[9] = 0;	// more_flags
		csmemset(bitmap + 0x50, 0, sizeof(bitmap_data) - 0x50);	// runtime data (zero in the map file)
	}

	// pictures for other bitmaps, added after their own: the 4-way sign-in's Xbox 360 controller (extra picture 7,
	// controller_signin 3, see controller_signin_bitmap_for_button_glyphs), and the Xbox's Controller S thumbstick
	// picture and button diagram (8 and 9: thumbsticks 2 and button_config 2) and profile menu pictures (10 and 11:
	// edit_profile 6, the Controller S, and 8, the Duke, see screen_button_glyphs_setting.cpp, and 7, the speakers for
	// Voice Output, see screen_cartographer_menus.cpp)
	for (uint32 index = 0; index < NUMBEROF(k_digsite_extra_picture_targets); index++)
	{
		const s_digsite_extra_picture_target* target = &k_digsite_extra_picture_targets[index];
		const datum target_tag = tag_loaded(_tag_group_bitmap, target->tag_name);
		if (target_tag == NONE || count < target->first_extra + target->count)
		{
			continue;
		}
		bitmap_group* target_group = bitmap_group_get(target_tag);
		if (target_group->bitmaps.count != target->stock_count)
		{
			continue;
		}
		tag_injection_extend_block(&target_group->bitmaps, sizeof(bitmap_data), target->count);
		const bitmap_data* stock = TAG_BLOCK_GET_ELEMENT((s_tag_block*)&target_group->bitmaps, 0, bitmap_data);
		for (uint32 i = 0; i < target->count; i++)
		{
			uint8* bitmap = (uint8*)TAG_BLOCK_GET_ELEMENT((s_tag_block*)&target_group->bitmaps, target->stock_count + i, bitmap_data);
			csmemcpy(bitmap, stock, sizeof(bitmap_data));
			*(int16*)(bitmap + 0x04) = target->width;
			*(int16*)(bitmap + 0x06) = target->height;
			*(int16*)(bitmap + 0x10) = target->width / 2;	// registration point
			*(int16*)(bitmap + 0x12) = target->height / 2;
			*(uint32*)(bitmap + 0x1C) = raw[target->first_extra + i][0];
			*(uint32*)(bitmap + 0x34) = raw[target->first_extra + i][1];
			bitmap[9] = 0;
			csmemset(bitmap + 0x50, 0, sizeof(bitmap_data) - 0x50);
		}
	}
	return;
}

// order of the DIGSITE list, by map file name (LAN edition: DIGSITE has no built-in levels any more, they are all
// map files in digsite_maps; builtin_level is kept for the list format)
// DIGSITE maps missing from this list are added at the end (built-in levels first, then map files A-Z)
struct s_digsite_list_entry
{
	bool builtin_level;
	const wchar_t* name;
};

static const s_digsite_list_entry k_digsite_list_order[] =
{
	{ false, L"backwoods" },          // Backwoods
	{ false, L"06_convergence" },     // 06 Convergence
	{ false, L"evergreen" },          // Evergreen
	{ false, L"fourth_station" },     // Fourth Station
	{ false, L"gauntlet" },           // Gauntlet
	{ false, L"missile_beach" },      // Missile Beach
	{ false, L"overboard" },          // Overboard
	{ false, L"shaft" },              // Shaft
	{ false, L"solitude" },           // Solitude
	{ false, L"soccer" },             // Soccer Match
	{ false, L"03_ascension" },       // Ascension 2003
	{ false, L"03_burial_mounds" },   // Burial Mounds 2003
	{ false, L"03_colossus" },        // Colossus 2003
	{ false, L"03_headlong" },        // Headlong 2003
	{ false, L"03_lockout" },         // Lockout 2003
	{ false, L"03_midship" },         // Midship 2003
	{ false, L"03_waterworks" },      // Waterworks 2003
	{ false, L"earth_ark" },          // Earth Ark
	{ false, L"bloodgulch_test" },    // Coagulation Test
	{ false, L"arcology" },           // Arcology
	{ false, L"arcology_playground" },// Playground (Arcology)
	{ false, L"m1_assault" },         // M1 Assault
	{ false, L"m1_defense" },         // M1 Defense
	{ false, L"m1_exploration" },     // M1 Exploration
	{ false, L"alphamoon" },          // Alpha Moon
	{ false, L"earthcity_e3" },       // E3 2003 Demo (campaign map)
};

// the EXCAVATED tab: these DIGSITE map files, in this order (listed there instead of under DIGSITE)
static const s_digsite_list_entry k_excavated_list_order[] =
{
	{ false, L"anchor_point" },       // Anchor Point
	{ false, L"artery" },             // Artery
	{ false, L"forerunner_sample" },  // Beach Battle
	{ false, L"cloud_city" },         // Cloud City
	{ false, L"convergence" },        // Convergence
	{ false, L"convict" },            // Convict
	{ false, L"covenant_sample" },    // Covenant
	{ false, L"timberland" },         // Deforestation
	{ false, L"human_sample" },       // Earth City
	{ false, L"example" },            // Example
	{ false, L"grotto" },             // Grotto
	{ false, L"permafrost" },         // Permafrost
	{ false, L"rodentia" },           // Rodentia
	{ false, L"sunken_chamber" },     // Sunken Chamber
};

// the DEFAULT list ends at this level (Tombstone), everything sorted after it is listed under DIGSITE
#define k_digsite_last_default_level_path "\\highplains"
#define k_digsite_last_default_level_sort_order_fallback 1500

// first bytes of the hash of a DIGSITE list entry that refers to a built-in level, followed by the level's map id
static const uint8 k_digsite_builtin_level_marker[8] = { 'D', 'I', 'G', 'S', 'I', 'T', 'E', 0xB1 };

// most built-in levels the DIGSITE tab lists (same as the game's multiplayer level limit)
#define k_maximum_number_of_digsite_builtin_levels 50u
// extra room in the CUSTOM/DIGSITE list for custom maps found after the screen opened
#define k_digsite_custom_map_list_spare_slots 32u

#define k_map_select_tab_index_offset 0x1A74
#define k_map_select_tab_changed_offset 0x1A78
#define k_map_select_custom_list_offset 0xA60
#define k_map_select_header_text_widget_index 3
#define k_map_list_data_offset 0x70
#define k_map_list_ignore_selection_offset 0x7E8
#define k_map_list_save_to_profile_offset 0x804
#define k_custom_map_ui_level_definition_size 0xC58

// the map select screen's tabs, in order. The game's own tab index is 0 on STANDARD (its DEFAULT list) and 1 on the
// others, which all use its CUSTOM list widget
enum e_map_select_tab
{
	_map_select_tab_standard,
	_map_select_tab_excavated,
	_map_select_tab_digsite,
	_map_select_tab_custom,
	k_map_select_tab_count
};

// the tab whose maps are in the CUSTOM list widget
static e_map_select_tab g_map_select_list_tab = _map_select_tab_custom;

static data_array* __cdecl levels_get_multiplayer_level_data(void)
{
	return INVOKE(0x5945E, 0x0, levels_get_multiplayer_level_data);
}

static const wchar_t* __cdecl multiplayer_ui_level_get_display_name(const s_multiplayer_ui_level_definition* level)
{
	return INVOKE(0x381CA5, 0x0, multiplayer_ui_level_get_display_name, level);
}

static void* list_data_entry_get(data_array* data, datum index)
{
	return (uint8*)data->data + data->size * DATUM_INDEX_TO_ABSOLUTE_INDEX(index);
}

static int32 digsite_get_last_default_level_sort_order(void)
{
	data_array* levels = levels_get_multiplayer_level_data();
	if (levels != nullptr)
	{
		for (datum level_index = data_next_index(levels, NONE); level_index != NONE; level_index = data_next_index(levels, level_index))
		{
			const int32 map_id = *(int32*)((uint8*)list_data_entry_get(levels, level_index) + 4);
			const s_multiplayer_ui_level_definition* level = levels_get_multiplayer_ui_level(map_id);
			if (level != nullptr && strstr(level->path, k_digsite_last_default_level_path) != nullptr)
			{
				return level->sort_order;
			}
		}
	}
	return k_digsite_last_default_level_sort_order_fallback;
}

static bool digsite_level_is_builtin_digsite(const s_multiplayer_ui_level_definition* level, int32 last_default_sort_order)
{
	return level != nullptr && level->sort_order > last_default_sort_order;
}

// file name of a map file without its folder and .map extension
static void custom_map_file_get_name(const wchar_t* file_path, wchar_t* out_name, size_t out_name_count)
{
	const wchar_t* file_name = file_path;
	for (const wchar_t* c = file_path; *c != L'\0'; c++)
	{
		if (*c == L'\\' || *c == L'/')
		{
			file_name = c + 1;
		}
	}

	wcsncpy_s(out_name, out_name_count, file_name, _TRUNCATE);
	wchar_t* extension = wcsrchr(out_name, L'.');
	if (extension != nullptr && _wcsicmp(extension, L".map") == 0)
	{
		*extension = L'\0';
	}
}

// compares map file names ignoring case, spaces, underscores and hyphens ("Earth Ark" matches "earth_ark")
static bool digsite_map_file_names_match(const wchar_t* a, const wchar_t* b)
{
	auto is_separator = [](wchar_t c) { return c == L' ' || c == L'_' || c == L'-'; };
	for (;;)
	{
		while (is_separator(*a)) a++;
		while (is_separator(*b)) b++;
		if (*a == L'\0' || *b == L'\0')
		{
			return *a == *b;
		}
		if (towlower(*a) != towlower(*b))
		{
			return false;
		}
		a++;
		b++;
	}
}

static bool custom_map_file_is_digsite(const wchar_t* file_path)
{
	wchar_t name[MAX_PATH];
	custom_map_file_get_name(file_path, name, NUMBEROF(name));

	for (const wchar_t* digsite_name : k_digsite_custom_map_files)
	{
		if (digsite_map_file_names_match(name, digsite_name))
		{
			return true;
		}
	}
	return false;
}

// <game install folder>\digsite_maps\ (DIGSITE map files are read from here, not from the maps or custom maps folders)
static const wchar_t* digsite_get_game_maps_folder(void)
{
	static wchar_t s_game_maps_folder[MAX_PATH] = L"";
	if (s_game_maps_folder[0] == L'\0')
	{
		wchar_t exe_path[MAX_PATH];
		const DWORD length = GetModuleFileNameW(NULL, exe_path, NUMBEROF(exe_path));
		if (length > 0 && length < NUMBEROF(exe_path))
		{
			wchar_t* last_separator = wcsrchr(exe_path, L'\\');
			if (last_separator != nullptr)
			{
				last_separator[1] = L'\0';
				swprintf_s(s_game_maps_folder, L"%sdigsite_maps\\", exe_path);
			}
		}
	}
	return s_game_maps_folder;
}

static bool custom_map_file_is_in_game_maps_folder(const wchar_t* file_path)
{
	const wchar_t* game_maps_folder = digsite_get_game_maps_folder();
	const size_t folder_length = wcslen(game_maps_folder);
	if (folder_length == 0 || _wcsnicmp(file_path, game_maps_folder, folder_length) != 0)
	{
		return false;
	}
	// directly in the folder, not in a sub-folder
	return wcschr(file_path + folder_length, L'\\') == nullptr && wcschr(file_path + folder_length, L'/') == nullptr;
}

static bool custom_map_entry_is_game_maps_folder_digsite(const s_custom_map_entry* entry)
{
	return custom_map_file_is_in_game_maps_folder(entry->file_path);
}

// the mainmenu.map multiplayer level whose scenario has the map file's name (DIGSITE map files that used to be
// built-in levels take their name, description and picture from it), nullptr if none
static const wchar_t* scenario_path_get_name_for_compare(const char* path, wchar_t* out_name, size_t out_name_count)
{
	const char* name = path;
	for (const char* c = path; *c != '\0'; c++)
	{
		if (*c == '\\' || *c == '/')
		{
			name = c + 1;
		}
	}
	size_t i = 0;
	for (; i + 1 < out_name_count && name[i] != '\0'; i++)
	{
		out_name[i] = (wchar_t)(uint8)name[i];
	}
	out_name[i] = L'\0';
	return out_name;
}

static const s_multiplayer_ui_level_definition* digsite_custom_map_get_level_definition(const wchar_t* file_path)
{
	wchar_t file_name[MAX_PATH];
	custom_map_file_get_name(file_path, file_name, NUMBEROF(file_name));

	data_array* levels = levels_get_multiplayer_level_data();
	if (levels == nullptr)
	{
		return nullptr;
	}

	const int32 last_default_sort_order = digsite_get_last_default_level_sort_order();
	for (datum level_index = data_next_index(levels, NONE); level_index != NONE; level_index = data_next_index(levels, level_index))
	{
		const int32 map_id = *(int32*)((uint8*)list_data_entry_get(levels, level_index) + 4);
		const s_multiplayer_ui_level_definition* level = levels_get_multiplayer_ui_level(map_id);
		if (!digsite_level_is_builtin_digsite(level, last_default_sort_order))
		{
			continue;
		}

		wchar_t scenario_name[MAX_PATH];
		scenario_path_get_name_for_compare(level->path, scenario_name, NUMBEROF(scenario_name));
		if (digsite_map_file_names_match(file_name, scenario_name))
		{
			return level;
		}
	}
	return nullptr;
}

// preview bitmap tag of a DIGSITE map file, NONE if it has none
static datum digsite_custom_map_preview_bitmap_get(const wchar_t* file_path, int16* out_bitmap_index)
{
	const s_multiplayer_ui_level_definition* level = digsite_custom_map_get_level_definition(file_path);
	if (level != nullptr && level->bitmap.index != NONE)
	{
		if (out_bitmap_index != nullptr)
		{
			*out_bitmap_index = 0;
		}
		return level->bitmap.index;
	}

	wchar_t name[MAX_PATH];
	custom_map_file_get_name(file_path, name, NUMBEROF(name));

	for (const s_digsite_custom_map_preview& preview : k_digsite_custom_map_previews)
	{
		if (digsite_map_file_names_match(name, preview.map_file_name))
		{
			if (out_bitmap_index != nullptr)
			{
				*out_bitmap_index = preview.bitmap_index;
			}
			return tag_loaded('bitm', preview.bitmap_tag_name);
		}
	}
	return NONE;
}

static void ui_bitmap_precache(datum bitmap_tag_index)
{
	INVOKE_TYPE(0x21D228, 0x0, void(__cdecl*)(datum), bitmap_tag_index);
}

// called with the map manager locked, at the end of the custom maps folder scan, before entries of missing files are removed
static void digsite_custom_maps_synchronize(c_map_manager* manager)
{
	if (manager->m_new_custom_map_entry_list_buffer == nullptr)
	{
		return;
	}

	// DIGSITE map files in the custom maps folder are ignored
	for (uint16 i = 0; i < manager->m_map_count; i++)
	{
		s_custom_map_entry* entry = &manager->m_new_custom_map_entry_list_buffer[i];
		if (custom_map_file_is_digsite(entry->file_path) && !custom_map_file_is_in_game_maps_folder(entry->file_path))
		{
			entry->entry_marked_for_deletion = true;
		}
	}

	s_custom_map_entry_linked_list** link = &manager->m_list_of_maps_to_insert_to_cache;
	while (*link != nullptr)
	{
		s_custom_map_entry_linked_list* node = *link;
		if (custom_map_file_is_digsite(node->custom_map_entry.file_path) && !custom_map_file_is_in_game_maps_folder(node->custom_map_entry.file_path))
		{
			*link = node->next;
			INVOKE_TYPE(0x287C23, 0x0, void(__cdecl*)(void*), node);
		}
		else
		{
			link = &node->next;
		}
	}

	// DIGSITE map files in the digsite_maps folder: keep the ones already loaded, queue new or changed ones
	const wchar_t* game_maps_folder = digsite_get_game_maps_folder();
	if (game_maps_folder[0] == L'\0')
	{
		return;
	}

	wchar_t search_path[k_map_file_path_size];
	if (swprintf_s(search_path, L"%s*.map", game_maps_folder) < 0)
	{
		return;
	}

	WIN32_FIND_DATAW find_data;
	HANDLE find_handle = FindFirstFileW(search_path, &find_data);
	if (find_handle == INVALID_HANDLE_VALUE)
	{
		return;
	}

	do
	{
		// every map file in digsite_maps is a DIGSITE map (the names listed above are only needed for their order,
		// previews, and to ignore copies left in the custom maps folder)
		if ((find_data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0)
		{
			continue;
		}

		wchar_t file_path[k_map_file_path_size];
		if (swprintf_s(file_path, L"%s%s", game_maps_folder, find_data.cFileName) < 0)
		{
			continue;
		}


		// also clears the entry's deletion mark
		s_custom_map_entry* existing_entry = nullptr;
		if (manager->find_matching_entries_by_file_path(file_path, &existing_entry, 1) > 0
			&& existing_entry != nullptr
			&& CompareFileTime(&existing_entry->file_time, &find_data.ftLastWriteTime) == 0)
		{
			continue;
		}

		bool already_queued = false;
		for (s_custom_map_entry_linked_list* node = manager->m_list_of_maps_to_insert_to_cache; node != nullptr; node = node->next)
		{
			if (_wcsicmp(node->custom_map_entry.file_path, file_path) == 0)
			{
				already_queued = true;
				break;
			}
		}
		if (already_queued)
		{
			continue;
		}

		// same as the game's folder scan: the node is read, validated and added to the cache by map_synchronize_process
		s_custom_map_entry_linked_list* node = (s_custom_map_entry_linked_list*)INVOKE_TYPE(0x287C86, 0x0, void*(__cdecl*)(uint32), sizeof(s_custom_map_entry_linked_list));
		if (node == nullptr)
		{
			break;
		}
		csmemset(node, 0, sizeof(s_custom_map_entry_linked_list));
		custom_map_file_get_name(find_data.cFileName, node->custom_map_entry.map_name, NUMBEROF(node->custom_map_entry.map_name));
		wcsncpy_s(node->custom_map_entry.file_path, file_path, _TRUNCATE);
		node->custom_map_entry.file_time = find_data.ftLastWriteTime;
		node->task_in_progress = false;
		node->async_task_id = NONE;
		node->map_valid = false;
		node->task_finished = false;
		node->next = manager->m_list_of_maps_to_insert_to_cache;
		manager->m_list_of_maps_to_insert_to_cache = node;
	} while (FindNextFileW(find_handle, &find_data));

	FindClose(find_handle);
}

static bool custom_map_file_is_excavated(const wchar_t* file_path)
{
	wchar_t name[MAX_PATH];
	custom_map_file_get_name(file_path, name, NUMBEROF(name));
	for (const s_digsite_list_entry& entry : k_excavated_list_order)
	{
		if (digsite_map_file_names_match(name, entry.name))
		{
			return true;
		}
	}
	return false;
}

// same as c_map_manager::get_custom_map_list_ids, but only the maps that belong to the CUSTOM, DIGSITE or EXCAVATED tab
static uint32 custom_map_list_get_ids_for_tab(s_secure_map_id* out_ids, uint32 out_ids_count, e_map_select_tab tab, std::wstring* out_file_names = nullptr)
{
	const bool digsite = (tab == _map_select_tab_digsite || tab == _map_select_tab_excavated);
	c_map_manager* manager = map_manager_get();
	c_critical_section_scope lock(manager->m_lock);

	uint32 count = 0;
	for (uint16 i = 0; i < manager->m_map_count; i++)
	{
		const s_custom_map_entry* entry = &manager->m_new_custom_map_entry_list_buffer[i];
		// CUSTOM: everything except DIGSITE map files; DIGSITE and EXCAVATED: DIGSITE map files from the digsite_maps
		// folder only, those of k_excavated_list_order on EXCAVATED
		const bool include = (digsite
			? custom_map_entry_is_game_maps_folder_digsite(entry)
				&& custom_map_file_is_excavated(entry->file_path) == (tab == _map_select_tab_excavated)
			: !custom_map_file_is_digsite(entry->file_path));
		if (!include)
		{
			continue;
		}

		if (out_ids != nullptr && count < out_ids_count)
		{
			csmemcpy(out_ids[count].hash, entry->hash, k_sha256_hash_size_bytes);
			ustrncpy(out_ids[count].map_name, entry->map_name, k_custom_map_name_length);
			if (digsite)
			{
				const s_multiplayer_ui_level_definition* level = digsite_custom_map_get_level_definition(entry->file_path);
				const wchar_t* level_name = (level != nullptr ? multiplayer_ui_level_get_display_name(level) : nullptr);
				if (level_name != nullptr && level_name[0] != L'\0')
				{
					ustrncpy(out_ids[count].map_name, level_name, k_custom_map_name_length);
				}
				const s_digsite_custom_map_description* override_text = digsite_custom_map_get_description(entry->file_path);
				if (override_text != nullptr && override_text->name != nullptr)
				{
					ustrncpy(out_ids[count].map_name, override_text->name, k_custom_map_name_length);
				}
			}
			if (out_file_names != nullptr)
			{
				wchar_t file_name[MAX_PATH];
				custom_map_file_get_name(entry->file_path, file_name, NUMBEROF(file_name));
				out_file_names[count] = file_name;
			}

			if (digsite)
			{
				const datum preview_bitmap = digsite_custom_map_preview_bitmap_get(entry->file_path, nullptr);
				if (preview_bitmap != NONE)
				{
					ui_bitmap_precache(preview_bitmap);
				}
			}
		}
		count++;
	}
	return count;
}

static void digsite_builtin_level_make_id(s_secure_map_id* id, int32 map_id, const wchar_t* name)
{
	csmemset(id, 0, sizeof(*id));
	if (name != nullptr)
	{
		wcsncpy_s(id->map_name, name, _TRUNCATE);
	}
	csmemcpy(id->hash, k_digsite_builtin_level_marker, sizeof(k_digsite_builtin_level_marker));
	csmemcpy(&id->hash[sizeof(k_digsite_builtin_level_marker)], &map_id, sizeof(map_id));
}

static bool digsite_builtin_level_get_map_id(const s_secure_map_id* id, int32* out_map_id)
{
	if (memcmp(id->hash, k_digsite_builtin_level_marker, sizeof(k_digsite_builtin_level_marker)) != 0)
	{
		return false;
	}
	csmemcpy(out_map_id, &id->hash[sizeof(k_digsite_builtin_level_marker)], sizeof(*out_map_id));
	return true;
}

// last part of a scenario path ("digsite\scenarios\multi\anchor_point\anchor_point" -> "anchor_point")
static std::wstring scenario_path_get_name(const char* path)
{
	const char* name = path;
	for (const char* c = path; *c != '\0'; c++)
	{
		if (*c == '\\' || *c == '/')
		{
			name = c + 1;
		}
	}

	std::wstring result;
	for (const char* c = name; *c != '\0'; c++)
	{
		result.push_back((wchar_t)(uint8)*c);
	}
	return result;
}

struct s_digsite_list_candidate
{
	s_secure_map_id id;
	std::wstring name;	// scenario name of a built-in level, file name of a map file
	bool builtin_level;
	bool added;
};

// entries of the DIGSITE tab, in the k_digsite_list_order order, or of the EXCAVATED tab, in the k_excavated_list_order order
static void digsite_list_get_ids(std::vector<s_secure_map_id>& out_ids, e_map_select_tab tab)
{
	std::vector<s_digsite_list_candidate> candidates;

	// built-in levels after Tombstone are no longer listed here (LAN edition: they are map files in digsite_maps,
	// listed below; the built-in entries are only hidden from DEFAULT)

	// DIGSITE map files, A-Z by the name shown in the list (used for files missing from k_digsite_list_order)
	const uint32 custom_map_count = custom_map_list_get_ids_for_tab(nullptr, 0, tab);
	if (custom_map_count > 0)
	{
		std::vector<s_secure_map_id> custom_ids(custom_map_count);
		std::vector<std::wstring> custom_file_names(custom_map_count);
		uint32 filled = custom_map_list_get_ids_for_tab(custom_ids.data(), custom_map_count, tab, custom_file_names.data());
		filled = (filled < custom_map_count ? filled : custom_map_count);

		std::vector<s_digsite_list_candidate> custom_candidates;
		for (uint32 i = 0; i < filled; i++)
		{
			s_digsite_list_candidate candidate;
			candidate.id = custom_ids[i];
			candidate.name = custom_file_names[i];
			candidate.builtin_level = false;
			candidate.added = false;
			custom_candidates.push_back(candidate);
		}
		std::sort(custom_candidates.begin(), custom_candidates.end(),
			[](const s_digsite_list_candidate& a, const s_digsite_list_candidate& b) { return _wcsicmp(a.id.map_name, b.id.map_name) < 0; });
		candidates.insert(candidates.end(), custom_candidates.begin(), custom_candidates.end());
	}

	const s_digsite_list_entry* order = (tab == _map_select_tab_excavated ? k_excavated_list_order : k_digsite_list_order);
	const size_t order_count = (tab == _map_select_tab_excavated ? NUMBEROF(k_excavated_list_order) : NUMBEROF(k_digsite_list_order));
	for (size_t order_index = 0; order_index < order_count; order_index++)
	{
		const s_digsite_list_entry& entry = order[order_index];
		for (s_digsite_list_candidate& candidate : candidates)
		{
			if (!candidate.added
				&& candidate.builtin_level == entry.builtin_level
				&& digsite_map_file_names_match(candidate.name.c_str(), entry.name))
			{
				out_ids.push_back(candidate.id);
				candidate.added = true;
				break;
			}
		}
	}

	for (s_digsite_list_candidate& candidate : candidates)
	{
		if (!candidate.added)
		{
			out_ids.push_back(candidate.id);
			candidate.added = true;
		}
	}
}

// fills the CUSTOM list widget's data with the entries of the CUSTOM, DIGSITE or EXCAVATED tab
static void custom_game_custom_map_list_populate(data_array* data, e_map_select_tab tab)
{
	const bool digsite = (tab == _map_select_tab_digsite || tab == _map_select_tab_excavated);
	if (data == nullptr)
	{
		return;
	}

	std::vector<s_secure_map_id> ids;

	if (digsite)
	{
		digsite_list_get_ids(ids, tab);
	}
	else
	{
		const uint32 custom_map_count = custom_map_list_get_ids_for_tab(nullptr, 0, _map_select_tab_custom);
		if (custom_map_count > 0)
		{
			ids.resize(custom_map_count);
			const uint32 filled = custom_map_list_get_ids_for_tab(ids.data(), custom_map_count, _map_select_tab_custom);
			ids.resize(filled < custom_map_count ? filled : custom_map_count);

			// CUSTOM keeps the order Cartographer used (last map first)
			std::reverse(ids.begin(), ids.end());
		}
	}

	data_delete_all(data);
	for (const s_secure_map_id& id : ids)
	{
		if (data->actual_count >= data->maximum_count)
		{
			break;
		}

		const datum index = datum_new(data);
		if (index == NONE)
		{
			break;
		}
		csmemcpy(list_data_entry_get(data, index), &id, sizeof(id));
	}
}

// c_custom_game_map_list (DEFAULT tab): drop the levels that are listed under DIGSITE
static void* __fastcall c_custom_game_map_list__constructor_hook(void* list, void* edx, int32 a2)
{
	void* result = INVOKE_TYPE(0x25A95E, 0x0, void*(__thiscall*)(void*, int32), list, a2);

	data_array* data = *(data_array**)((uint8*)list + k_map_list_data_offset);
	if (data != nullptr && data->size == 8)
	{
		const int32 last_default_sort_order = digsite_get_last_default_level_sort_order();

		std::vector<uint64> kept_entries;
		bool removed = false;
		for (datum index = data_next_index(data, NONE); index != NONE; index = data_next_index(data, index))
		{
			uint64 entry;
			csmemcpy(&entry, list_data_entry_get(data, index), sizeof(entry));
			const int32 map_id = (int32)(entry >> 32);
			if (digsite_level_is_builtin_digsite(levels_get_multiplayer_ui_level(map_id), last_default_sort_order))
			{
				removed = true;
			}
			else
			{
				kept_entries.push_back(entry);
			}
		}

		if (removed)
		{
			data_delete_all(data);
			for (uint64 entry : kept_entries)
			{
				const datum index = datum_new(data);
				if (index == NONE)
				{
					break;
				}
				// keep the new datum header (first 2 bytes), restore the rest of the entry
				csmemcpy((uint8*)list_data_entry_get(data, index) + 2, (uint8*)&entry + 2, sizeof(entry) - 2);
			}
		}
	}

	return result;
}

// c_screen_custom_game_map_select::handle_event: tabs go STANDARD (DEFAULT) -> EXCAVATED -> DIGSITE -> CUSTOM and wrap
// around both ways; the game's own tab index stays 0 (DEFAULT list) or 1 (CUSTOM list widget, used by the other three)
static bool __fastcall c_screen_custom_game_map_select__handle_event(void* screen, void* edx, int32* event_record)
{
	const int32 event_type = *event_record;
	if (event_type == _user_interface_event_type_tab_left || event_type == _user_interface_event_type_tab_right)
	{
		uint8* screen_data = (uint8*)screen;
		int32* game_tab = (int32*)(screen_data + k_map_select_tab_index_offset);

		int32 tab = (*game_tab == 0 ? _map_select_tab_standard : g_map_select_list_tab);
		// right: on to the next tab, left: back to the one before
		tab = (event_type == _user_interface_event_type_tab_right ? (tab + 1) % k_map_select_tab_count : (tab + k_map_select_tab_count - 1) % k_map_select_tab_count);

		if (tab != _map_select_tab_standard && tab != g_map_select_list_tab)
		{
			g_map_select_list_tab = (e_map_select_tab)tab;
			data_array* custom_list_data = *(data_array**)(screen_data + k_map_select_custom_list_offset + k_map_list_data_offset);
			custom_game_custom_map_list_populate(custom_list_data, g_map_select_list_tab);
		}

		*game_tab = (tab == _map_select_tab_standard ? 0 : 1);
		*(bool*)(screen_data + k_map_select_tab_changed_offset) = true;
		return true;
	}

	return INVOKE_TYPE(0x25A4C0, 0x0, bool(__thiscall*)(void*, int32*), screen, event_record);
}

// c_screen_custom_game_map_select::update: header reads EXCAVATED or DIGSITE on those tabs (CUSTOM keeps the game's)
static void __fastcall c_screen_custom_game_map_select__update(void* screen, void* edx)
{
	INVOKE_TYPE(0x25A65D, 0x0, void(__thiscall*)(void*), screen);

	if (g_map_select_list_tab != _map_select_tab_custom
		&& *(int32*)((uint8*)screen + k_map_select_tab_index_offset) == 1)
	{
		void* header_text = INVOKE_TYPE(0x211973, 0x0, void*(__thiscall*)(void*, int32), screen, k_map_select_header_text_widget_index);
		if (header_text != nullptr)
		{
			INVOKE_TYPE(0x21BAA9, 0x0, void(__thiscall*)(void*, const wchar_t*), header_text,
				g_map_select_list_tab == _map_select_tab_excavated ? L"EXCAVATED" : L"DIGSITE");
		}
	}
}

// map preview and description of the selected CUSTOM/DIGSITE entry
static bool __cdecl map_select_get_custom_map_ui_level_definition(const s_secure_map_id* id, uint8* out_level_definition)
{
	int32 map_id;
	if (id != nullptr && digsite_builtin_level_get_map_id(id, &map_id))
	{
		csmemset(out_level_definition, 0, k_custom_map_ui_level_definition_size);

		const s_multiplayer_ui_level_definition* level = levels_get_multiplayer_ui_level(map_id);
		if (level == nullptr)
		{
			return false;
		}

		if (level->bitmap.index != NONE)
		{
			*(void**)out_level_definition = INVOKE_TYPE(0x37D482, 0x0, void*(__cdecl*)(datum, int32), level->bitmap.index, 0);
		}
		const wchar_t* name = multiplayer_ui_level_get_display_name(level);
		if (name != nullptr)
		{
			wcsncpy_s((wchar_t*)(out_level_definition + 4), k_custom_map_name_length, name, _TRUNCATE);
		}
		csmemcpy(out_level_definition + 0x244, level->level_descriptions.description, sizeof(level->level_descriptions.description));
		return true;
	}

	const bool result = INVOKE_TYPE(0x59369, 0x0, bool(__cdecl*)(const s_secure_map_id*, uint8*), id, out_level_definition);

	// custom maps have no preview picture, except the DIGSITE ones
	s_custom_map_entry* entry = nullptr;
	if (result
		&& id != nullptr
		&& map_manager_get()->get_entry_by_id(id, &entry)
		&& entry != nullptr
		&& custom_map_entry_is_game_maps_folder_digsite(entry))
	{
		const s_multiplayer_ui_level_definition* level = digsite_custom_map_get_level_definition(entry->file_path);
		if (level != nullptr)
		{
			const wchar_t* name = multiplayer_ui_level_get_display_name(level);
			if (name != nullptr && name[0] != L'\0')
			{
				wcsncpy_s((wchar_t*)(out_level_definition + 4), k_custom_map_name_length, name, _TRUNCATE);
			}
			csmemcpy(out_level_definition + 0x244, level->level_descriptions.description, sizeof(level->level_descriptions.description));
		}

		const s_digsite_custom_map_description* override_text = digsite_custom_map_get_description(entry->file_path);
		if (override_text != nullptr && override_text->name != nullptr)
		{
			wcsncpy_s((wchar_t*)(out_level_definition + 4), k_custom_map_name_length, override_text->name, _TRUNCATE);
		}
		if (override_text != nullptr && override_text->description != nullptr)
		{
			wchar_t(*descriptions)[128] = (wchar_t(*)[128])(out_level_definition + 0x244);
			for (uint32 language = 0; language < k_language_count; language++)
			{
				wcsncpy_s(descriptions[language], 128, override_text->description, _TRUNCATE);
			}
		}

		int16 bitmap_index = 0;
		const datum preview_bitmap = digsite_custom_map_preview_bitmap_get(entry->file_path, &bitmap_index);
		if (preview_bitmap != NONE
			&& bitmap_index < bitmap_group_get(preview_bitmap)->bitmaps.count)
		{
			ui_bitmap_precache(preview_bitmap);
			*(void**)out_level_definition = bitmap_group_get_bitmap(preview_bitmap, bitmap_index);
		}
	}
	return result;
}

struct bitmap_data* custom_map_get_preview_bitmap(const s_secure_map_id* custom_map_id)
{
	if (custom_map_id == nullptr)
	{
		return nullptr;
	}

	uint8* level_definition = new uint8[k_custom_map_ui_level_definition_size];
	csmemset(level_definition, 0, k_custom_map_ui_level_definition_size);
	bitmap_data* preview = nullptr;
	if (map_select_get_custom_map_ui_level_definition(custom_map_id, level_definition))
	{
		preview = *(bitmap_data**)level_definition;
	}
	delete[] level_definition;
	return preview;
}

/* custom campaign maps (LAN edition) */

// Campaign (solo) map files from the custom maps folder are listed on the CUSTOM tab with the multiplayer maps.
// Picking one starts it straight away as a campaign game on Normal for the players on this PC (1, or 2 in
// split screen co-op); it can't be played with System Link players.

static void __cdecl close_cache_header(HANDLE* map_handle);

// true when the custom map is a campaign map, *out_scenario_path is its scenario path
static bool custom_map_is_campaign(const s_secure_map_id* id, char* out_scenario_path, size_t out_scenario_path_size)
{
	wchar_t file_path[k_map_file_path_size];
	{
		c_map_manager* manager = map_manager_get();
		c_critical_section_scope lock(manager->m_lock);
		s_custom_map_entry* entry = nullptr;
		if (!manager->get_entry_by_id(id, &entry) || entry == nullptr)
		{
			return false;
		}
		wcsncpy_s(file_path, entry->file_path, _TRUNCATE);
	}

	cache_file_header header;
	HANDLE map_handle;
	if (!open_cache_header(file_path, &header, &map_handle))
	{
		return false;
	}
	close_cache_header(&map_handle);

	if (header.type != _scenario_type_solo)
	{
		return false;
	}
	strncpy_s(out_scenario_path, out_scenario_path_size, header.scenario_path, _TRUNCATE);
	return true;
}

static void custom_campaign_map_show_error(uint16 user_flags, const wchar_t* title, const wchar_t* body)
{
	screen_error_ok_dialog_with_custom_text(_user_interface_channel_type_gameshell_dialog, _ui_error_generic, _window_4, (int16)user_flags, nullptr, nullptr, title, body);
	return;
}

static void custom_campaign_map_launch(const s_secure_map_id* id, const char* scenario_path)
{
	const uint16 user_flags = user_interface_controller_get_signed_in_controllers_mask();
	uint32 local_player_count = user_interface_controller_get_signed_in_controller_count();
	local_player_count = PIN(local_player_count, 1, k_number_of_users);

	if (network_life_cycle_get_state() != _life_cycle_state_none
		&& (uint32)user_interface_squad_get_player_count() > local_player_count)
	{
		custom_campaign_map_show_error(user_flags, L"Campaign Map",
			L"Custom campaign maps can only be played by the players on this PC. Play it from a Split Screen lobby without System Link players.");
		return;
	}

	if (local_player_count > k_maximum_coop_players)
	{
		custom_campaign_map_show_error(user_flags, L"Too Many Players",
			L"Co-op campaign is for 2 players. Sign out players to play this campaign map.");
		return;
	}

	static s_game_options options;
	game_options_new(&options);
	options.game_mode = _game_mode_campaign;
	options.is_custom_map = true;
	options.custom_map_id = *id;
	MultiByteToWideChar(CP_UTF8, 0, scenario_path, -1, options.scenario_path, NUMBEROF(options.scenario_path));
	options.difficulty = _campaign_difficulty_level_normal;
	options.coop = local_player_count > 1;
	game_options_setup_default_players(local_player_count, &options);

	// leave the lobby, then load the map as a campaign game
	if (network_life_cycle_get_state() != _life_cycle_state_none)
	{
		network_life_cycle_end();
	}
	main_game_change(&options);
	return;
}

// c_custom_game_custom_map_list item pressed: built-in DIGSITE levels are selected like on the DEFAULT tab,
// campaign map files start as a campaign game
static void __fastcall c_custom_game_custom_map_list__handle_item_pressed(void* list, void* edx, void* item, datum* item_index)
{
	uint8* list_data = (uint8*)list;
	data_array* data = *(data_array**)(list_data + k_map_list_data_offset);

	int32 map_id;
	if (item_index != nullptr
		&& *item_index != NONE
		&& data != nullptr
		&& *(bool*)(list_data + k_map_list_ignore_selection_offset) == false
		&& digsite_builtin_level_get_map_id((const s_secure_map_id*)list_data_entry_get(data, *item_index), &map_id))
	{
		if (*(bool*)(list_data + k_map_list_save_to_profile_offset))
		{
			uint8* profile = (uint8*)INVOKE_TYPE(0x209B9D, 0x0, void*(__cdecl*)(void));
			*(uint8*)(profile + 0xEE) = 3;
			*(int32*)(profile + 0xF4) = map_id;
			csmemset(profile + 0xF8, 0, sizeof(s_secure_map_id));
			const s_multiplayer_ui_level_definition* level = levels_get_multiplayer_ui_level(map_id);
			const wchar_t* name = (level != nullptr ? multiplayer_ui_level_get_display_name(level) : nullptr);
			wcsncpy_s((wchar_t*)(profile + 0x258), 32, (name != nullptr ? name : L""), _TRUNCATE);
			INVOKE_TYPE(0x209C3E, 0x0, void(__cdecl*)(void));
		}
		else
		{
			INVOKE_TYPE(0x21557F, 0x0, void(__cdecl*)(int32, int32), NONE, map_id);
		}

		void* screen = INVOKE_TYPE(0x211BA1, 0x0, void*(__thiscall*)(void*), list);
		void** screen_vtable = *(void***)screen;
		const int32 channel = ((int32(__thiscall*)(void*))screen_vtable[0x80 / 4])(screen);
		const int32 window = ((int32(__thiscall*)(void*))screen_vtable[0x84 / 4])(screen);
		INVOKE_TYPE(0x2096DA, 0x0, void(__cdecl*)(int32, int32), channel, window);
		return;
	}

	if (item_index != nullptr
		&& *item_index != NONE
		&& data != nullptr
		&& *(bool*)(list_data + k_map_list_ignore_selection_offset) == false
		&& *(bool*)(list_data + k_map_list_save_to_profile_offset) == false)
	{
		const s_secure_map_id* id = (const s_secure_map_id*)list_data_entry_get(data, *item_index);
		char scenario_path[k_maximum_filename_length];
		if (custom_map_is_campaign(id, scenario_path, NUMBEROF(scenario_path)))
		{
			const s_secure_map_id selected_id = *id;
			custom_campaign_map_launch(&selected_id, scenario_path);
			return;
		}
	}

	INVOKE_TYPE(0x25ACD8, 0x0, void(__thiscall*)(void*, void*, datum*), list, item, item_index);
}

static void map_select_digsite_tab_apply_patches(void)
{
	// DEFAULT list without the DIGSITE levels
	PatchCall(Memory::GetAddressRelative(0x64F715), c_custom_game_map_list__constructor_hook);

	// c_screen_custom_game_map_select vtable: handle_event and update
	WritePointer(Memory::GetAddressRelative(0x7D9194) + 12 * sizeof(void*), (void*)c_screen_custom_game_map_select__handle_event);
	WritePointer(Memory::GetAddressRelative(0x7D9194) + 3 * sizeof(void*), (void*)c_screen_custom_game_map_select__update);

	// c_custom_game_custom_map_list vtable: item pressed
	WritePointer(Memory::GetAddressRelative(0x7DB06C) + 26 * sizeof(void*), (void*)c_custom_game_custom_map_list__handle_item_pressed);

	// preview and description of built-in DIGSITE levels on the map select screen, and the preview of DIGSITE map files
	// everywhere the game shows a custom map's details (map select screen, pregame lobby, game setup screens)
	const uintptr_t custom_map_ui_level_definition_calls[] =
	{
		0x5B0955, 0x61668A, 0x6196D5, 0x643208, 0x643BA7, 0x647674, 0x64A9BF, 0x64F214, 0x65A84D
	};
	for (uintptr_t call : custom_map_ui_level_definition_calls)
	{
		PatchCall(Memory::GetAddressRelative(call), map_select_get_custom_map_ui_level_definition);
	}
}

// custom map selection list code
class c_custom_game_custom_map_list // : public c_list_widget
{
public:
	//c_list_item_widget item_widget[14];

	c_custom_game_custom_map_list* constructor_hook(int a2)
	{
		typedef c_custom_game_custom_map_list*(__thiscall* original_constructor_t)(c_custom_game_custom_map_list*, int);
		auto p_original_constructor = Memory::GetAddress<original_constructor_t>(0x25AE3B);

		// execute first part of the function
		p_original_constructor(this, a2);
		// then load the map list

		// here we replace the custom map list allocator
		DWORD thisptr = (DWORD)this;

		data_array** custom_map_menu_list = (data_array**)(thisptr + 112);

		// the list is shared by the CUSTOM and DIGSITE tabs, so leave room for the built-in DIGSITE levels as well
		uint32 custom_map_available_count = map_manager_get()->get_custom_map_list_ids(nullptr, 0);
		*custom_map_menu_list = ui_list_data_new("custom game custom maps",
			custom_map_available_count + k_maximum_number_of_digsite_builtin_levels + k_digsite_custom_map_list_spare_slots,
			sizeof(s_secure_map_id));
		data_make_valid(*custom_map_menu_list);

		g_map_select_list_tab = _map_select_tab_custom;
		custom_game_custom_map_list_populate(*custom_map_menu_list, _map_select_tab_custom);

		_slot_linker* linker = (_slot_linker*)(thisptr + 172);
		_slot* slot = (_slot*)(thisptr + 2032);
		linker->link(slot);
		return this;
	}
};
//ASSERT_STRUCT_SIZE(c_custom_game_custom_map_list, 3292);

CLASS_HOOK_DECLARE_LABEL(c_custom_game_custom_map_list__constructor_hook, c_custom_game_custom_map_list::constructor_hook);
static __declspec(naked) void jmp_c_custom_game_custom_map_list_constructor_hook()
{
	CLASS_HOOK_JMP(c_custom_game_custom_map_list__constructor_hook, c_custom_game_custom_map_list::constructor_hook);
}

void c_map_manager::ApplyCustomMapExtensionLimitPatches()
{
	WriteJmpTo(Memory::GetAddressRelative(0x44CF41, 0x441819), jmp_get_entry_by_id);
	WriteJmpTo(Memory::GetAddressRelative(0x44CC30, 0x490356), jmp_load_custom_map_data_cache);
	WriteJmpTo(Memory::GetAddressRelative(0x4C19B4, 0x48F0F5), jmp_mark_all_cached_maps_for_deletion);
	WriteJmpTo(Memory::GetAddressRelative(0x4C1D65, 0x48F4A6), jmp_find_matching_entries_by_file_path);
	WriteJmpTo(Memory::GetAddressRelative(0x4C1C1F, 0x48F360), jmp_find_matching_entries_by_map_name_and_hash);
	WriteJmpTo(Memory::GetAddressRelative(0x4C2669, 0x48FDAA), jmp_delete_single_entry);
	WriteJmpTo(Memory::GetAddressRelative(0x44CDA6, 0x441677), jmp_remove_duplicates_and_add_entry);
	WriteJmpTo(Memory::GetAddressRelative(0x4C2D4D, 0x49048E), jmp_save_custom_map_data);
	WriteJmpTo(Memory::GetAddressRelative(0x4C27F3, 0x48FF34), jmp_remove_marked_for_deletion);
	WriteJmpTo(Memory::GetAddressRelative(0x4C259B, 0x48FCDC), jmp_add_entry);
	WriteJmpTo(Memory::GetAddressRelative(0x44CD1E, 0x4415EF), jmp_remove_duplicates_write_entry_data_and_add);

	PatchCall(Memory::GetAddressRelative(0x439E56, 0x40BAB8), jmp_start_custom_map_sync);

	// custom map data menu list hook/patches
	if (!shell_is_dedicated_server())
	{
		PatchCall(Memory::GetAddressRelative(0x64F708), jmp_c_custom_game_custom_map_list_constructor_hook);

		// DIGSITE tab on the custom game map select screen
		map_select_digsite_tab_apply_patches();

		// jump to function end just before updating custom map list
		// jmp near 0xB7
		BYTE jmp_to_epilog_sub_65AE3B[] = { 0xE9, 0xB7, 0x00, 0x00, 0x00 };
		WriteBytes(Memory::GetAddressRelative(0x65AEFD), jmp_to_epilog_sub_65AE3B, sizeof(jmp_to_epilog_sub_65AE3B));
	}
	else
	{
		WriteJmpTo(Memory::GetAddressRelative(0x0, 0x4418F9), jmp_get_custom_map_list_ids_by_map_name);
	}

	WriteJmpTo(Memory::GetAddressRelative(0x4C18BD, 0x48EFFE), jmp_initialize);

	// replace game's atexit cleanup impl
	WriteJmpTo(Memory::GetAddressRelative(0x79A0DC, 0x73E9E5), jmp_cleanup);

	PatchCall(Memory::GetAddress(0x1E49A2, 0x1EDF0), validate_and_read_custom_map_data);
	PatchCall(Memory::GetAddress(0x4D3BA, 0x417FE), validate_and_read_custom_map_data);
	PatchCall(Memory::GetAddress(0x4CF26, 0x41D4E), validate_and_read_custom_map_data);
	PatchCall(Memory::GetAddress(0x8928, 0x1B6482), validate_and_read_custom_map_data);
}

/* private code */

static int32 get_directory_path_from_id(e_directory_id id, LPCWSTR pMore, LPWSTR pszPath, bool is_folder)
{
	typedef int(__cdecl* t_get_directory_path_from_id)(e_directory_id id, LPCWSTR pMore, LPWSTR pszPath, bool is_folder);
	auto p_get_directory_path_by_id = Memory::GetAddressRelative<t_get_directory_path_from_id>(0x48EF9E, 0x474A15);
	return p_get_directory_path_by_id(id, pMore, pszPath, is_folder);
}

static bool open_cache_header(const wchar_t* file_path, void* cache_header_ptr, HANDLE* map_handle)
{
	typedef char(__cdecl open_cache_header_t)(const wchar_t* file_path, void* lpBuffer, HANDLE* map_handle, DWORD NumberOfBytesRead);
	auto p_open_cache_header = Memory::GetAddress<open_cache_header_t*>(0x642D0, 0x4C327);
	return p_open_cache_header(file_path, cache_header_ptr, map_handle, 0);
}

static void __cdecl close_cache_header(HANDLE* map_handle)
{
	INVOKE(0x64C03, 0x4CC5A, close_cache_header, map_handle);
	return;
}

static bool __cdecl validate_and_read_custom_map_data(s_custom_map_entry* custom_map_entry)
{
	cache_file_header header;
	HANDLE map_cache_handle;
	wchar_t* file_name = custom_map_entry->file_path;
	if (!open_cache_header(file_name, &header, &map_cache_handle))
		return false;
	if (header.header_signature != 'head' || header.footer_signature != 'foot' || header.file_size <= 0 || header.version != 8)
	{
		LOG_TRACE_FUNCW(L"\"{}\" has invalid header", file_name);
		return false;
	}
	if (header.type > 5 || header.type < 0)
	{
		LOG_TRACE_FUNCW(L"\"{}\" has bad scenario type", file_name);
		return false;
	}
	if (strnlen_s(header.name, k_custom_map_name_length) >= 32 || strnlen_s(header.version_string, 32) >= 32)
	{
		LOG_TRACE_FUNCW(L"\"{}\" has invalid version or name string", file_name);
		return false;
	}
	if (header.type != _scenario_type_multiplayer && header.type != _scenario_type_solo)
	{
		LOG_TRACE_FUNCW(L"\"{}\" is not playable", file_name);
		return false;
	}

	close_cache_header(&map_cache_handle);
	// needed because the game loads the human readable map name and description from scenario after checks
	// without this the map is just called by it's file name

	// todo move the code for loading the descriptions to our code and get rid of this
	typedef int(__cdecl* validate_and_add_custom_map_internal_t)(s_custom_map_entry*);
	auto validate_and_add_custom_map_internal = Memory::GetAddress<validate_and_add_custom_map_internal_t>(0x4F690, 0x56890);
	if (!validate_and_add_custom_map_internal(custom_map_entry))
	{
		LOG_TRACE_FUNCW(L"warning \"{}\" has bad checksums or is blacklisted, map may not work correctly", file_name);
		std::wstring fallback_name;
		if (strnlen_s(header.name, sizeof(header.name)) > 0) {
			wchar_t fallback_name_c[32];
			utf8_string_to_wchar_string(header.name, fallback_name_c, NUMBEROF(fallback_name_c));
			fallback_name.append(fallback_name_c);
		}
		else {
			std::wstring full_file_name = file_name;
			auto start = full_file_name.find_last_of('\\');
			fallback_name = full_file_name.substr(start != std::wstring::npos ? start : 0, full_file_name.find_last_not_of('.'));
		}
		wcsncpy_s(custom_map_entry->map_name, fallback_name.c_str(), fallback_name.length());
	}
	// load the map even if some of the checks failed, will still mostly work
	return true;
}

// '50 map limit removal' region end
#pragma endregion