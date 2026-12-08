// Copyright 2023, Shawn Wallace
// SPDX-License-Identifier: BSL-1.0
/*!
 * @file
 * @brief OpenVR IVRSettings interface implementation.
 * @author Shawn Wallace <yungwallace@live.com>
 * @ingroup drv_steamvr_lh
 */

#include <openvr_driver.h>
#include <optional>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <string_view>
#include <system_error>

#include "settings.hpp"
#include "context.hpp"
#include "util/u_json.hpp"

using namespace std::string_view_literals;

// Default to 100% brightness.
DEBUG_GET_ONCE_FLOAT_OPTION(lh_default_brightness, "LH_DEFAULT_BRIGHTNESS", 1.0)
DEBUG_GET_ONCE_BOOL_OPTION(lh_standby_on_exit, "LH_STANDBY_ON_EXIT", false)
// Driver setting overrides, "section/key=value;section/key=value", e.g. "driver_lighthouse/forceSoloEdid=1".
DEBUG_GET_ONCE_OPTION(lh_settings, "LH_SETTINGS", nullptr)
// Pin the HMD to its single-mode EDID for this refresh rate (Index: 80, 90, 120 or 144); 0 keeps the combined EDID.
// Shorthand for LH_SETTINGS="driver_lighthouse/forceSoloEdid=1;steamvr/preferredRefreshRate=<hz>".
DEBUG_GET_ONCE_NUM_OPTION(lh_refresh_rate, "LH_REFRESH_RATE", 0)
/*
 * Make the HMD re-plug its display link at startup when the GPU has no EDID from it.
 *
 * The Index drops its DisplayPort link whenever the driver stops and whenever its video config changes. If the GPU
 * then fails to read the EDID, NVIDIA keeps a generic 640x480 fallback EDID and direct mode can't find the HMD until
 * the link comes up again. Any video config change makes the HMD re-plug, so flip the HDCP 1.4 legacy flag, which
 * leaves the EDID and refresh rate as they are.
 *
 * 0: off, 1 (default): when no DRM connector has a Valve EDID, 2: always (testing).
 */
DEBUG_GET_ONCE_NUM_OPTION(lh_edid_recover, "LH_EDID_RECOVER", 1)

using xrt::auxiliary::util::json::JSONNode;

static bool
drm_has_valve_edid()
{
	std::error_code ec;
	for (const auto &entry : std::filesystem::directory_iterator("/sys/class/drm", ec)) {
		std::ifstream file(entry.path() / "edid", std::ios::binary);
		unsigned char edid[10];
		if (!file.read(reinterpret_cast<char *>(edid), sizeof(edid))) {
			continue;
		}
		// Manufacturer ID: big-endian, three 5-bit letters, "VLV".
		if (edid[8] == 0x59 && edid[9] == 0x96) {
			return true;
		}
	}
	return false;
}

static void
parse_overrides(const char *str, std::unordered_map<std::string, std::string> &out)
{
	if (str == nullptr) {
		return;
	}

	std::string_view rest{str};
	while (!rest.empty()) {
		size_t end = rest.find(';');
		std::string_view item = rest.substr(0, end);
		rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end + 1);

		size_t eq = item.find('=');
		if (eq == std::string_view::npos || eq == 0) {
			U_LOG_W("LH_SETTINGS: ignoring '%.*s', expected section/key=value", (int)item.size(), item.data());
			continue;
		}
		out[std::string{item.substr(0, eq)}] = std::string{item.substr(eq + 1)};
		U_LOG_I("LH_SETTINGS: %.*s", (int)item.size(), item.data());
	}
}

std::optional<std::string>
Settings::get_override(const char *pchSection, const char *pchSettingsKey) const
{
	if (overrides.empty()) {
		return std::nullopt;
	}

	auto it = overrides.find(std::string{pchSection} + "/" + pchSettingsKey);
	if (it == overrides.end()) {
		return std::nullopt;
	}
	return it->second;
}

void
Settings::on_driver_log(const char *pchLogMessage)
{
	const char *line = std::strstr(pchLogMessage, "Current VideoMode EdidId=");
	if (line == nullptr) {
		return;
	}

	int edid_id = 0;
	int hdcp14 = 0;
	if (std::sscanf(line, "Current VideoMode EdidId=%d HDCP14LegacyCompat=%d", &edid_id, &hdcp14) == 2) {
		current_hdcp14 = hdcp14 != 0 ? 1 : 0;
	}
}

/*!
 * Answer for steamvr/hdcp14legacyCompatibility under LH_EDID_RECOVER, nullopt to answer as usual.
 * @param overridden The setting is in LH_SETTINGS.
 */
std::optional<bool>
Settings::edid_recover_hdcp14(bool overridden) const
{
	int64_t mode = debug_get_num_option_lh_edid_recover();
	int hdcp14 = current_hdcp14;
	if (mode <= 0 || hdcp14 < 0) {
		return std::nullopt;
	}

	bool forced = mode >= 2;
	if (forced || !drm_has_valve_edid()) {
		U_LOG_W("LH_EDID_RECOVER: %s; flipping the HDCP 1.4 legacy flag %d -> %d so the HMD re-plugs its display",
		        forced ? "forced" : "no DRM connector has the HMD's EDID (GPU fallback EDID?)", hdcp14, !hdcp14);
		return hdcp14 == 0;
	}

	// The GPU sees the HMD: keep the active flag rather than re-plug for nothing.
	if (overridden) {
		return std::nullopt;
	}
	return hdcp14 != 0;
}

Settings::Settings(const std::string &steam_install, const std::string &steamvr_install, Context *context)
    : steamvr_settings(JSONNode::loadFromFile(steam_install + "/config/steamvr.vrsettings")),
      driver_defaults(
          JSONNode::loadFromFile(steamvr_install + "/drivers/lighthouse/resources/settings/default.vrsettings")),
      context{context}
{
	analog_gain = debug_get_float_option_lh_default_brightness();
	parse_overrides(debug_get_option_lh_settings(), overrides);
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters)
const char *
Settings::GetSettingsErrorNameFromEnum(vr::EVRSettingsError eError)
{
	return nullptr;
}

void
Settings::SetBool(const char *pchSection, const char *pchSettingsKey, bool bValue, vr::EVRSettingsError *peError)
{}

void
Settings::SetInt32(const char *pchSection, const char *pchSettingsKey, int32_t nValue, vr::EVRSettingsError *peError)
{}

void
Settings::SetFloat(const char *pchSection, const char *pchSettingsKey, float flValue, vr::EVRSettingsError *peError)
{
	if (pchSection == std::string_view{vr::k_pch_SteamVR_Section} && pchSettingsKey == "analogGain"sv) {
		analog_gain = flValue;
		context->add_vendor_event(vr::VREvent_SteamVRSectionSettingChanged);
	}
}

void
Settings::SetString(const char *pchSection,
                    const char *pchSettingsKey,
                    const char *pchValue,
                    vr::EVRSettingsError *peError)
{}

bool
Settings::GetBool(const char *pchSection, const char *pchSettingsKey, vr::EVRSettingsError *peError)
{
	U_LOG_IFL_T(context->log_level, "[settings] GetBool %s/%s", pchSection, pchSettingsKey);

	auto value = get_override(pchSection, pchSettingsKey);

	if (pchSection == std::string_view{vr::k_pch_SteamVR_Section} &&
	    pchSettingsKey == "hdcp14legacyCompatibility"sv) {
		if (auto recover = edid_recover_hdcp14(value.has_value())) {
			return *recover;
		}
	}

	if (value) {
		return *value == "1" || *value == "true";
	}

	if (pchSection == "driver_lighthouse"sv && pchSettingsKey == "forceSoloEdid"sv &&
	    debug_get_num_option_lh_refresh_rate() > 0) {
		return true;
	}

	if (pchSection == std::string_view{vr::k_pch_Power_Section} && pchSettingsKey == "powerOffOnExit"sv)
		return debug_get_bool_option_lh_standby_on_exit();

	return false;
}

int32_t
Settings::GetInt32(const char *pchSection, const char *pchSettingsKey, vr::EVRSettingsError *peError)
{
	U_LOG_IFL_T(context->log_level, "[settings] GetInt32 %s/%s", pchSection, pchSettingsKey);

	if (auto value = get_override(pchSection, pchSettingsKey)) {
		return (int32_t)std::strtol(value->c_str(), nullptr, 0);
	}

	return 0;
}

float
Settings::GetFloat(const char *pchSection, const char *pchSettingsKey, vr::EVRSettingsError *peError)
{
	U_LOG_IFL_T(context->log_level, "[settings] GetFloat %s/%s", pchSection, pchSettingsKey);

	if (auto value = get_override(pchSection, pchSettingsKey)) {
		return std::strtof(value->c_str(), nullptr);
	}

	if (!strcmp(pchSection, vr::k_pch_SteamVR_Section)) {
		if (!strcmp(pchSettingsKey, "preferredRefreshRate")) {
			return (float)debug_get_num_option_lh_refresh_rate();
		}
		if (!strcmp(pchSettingsKey, "analogGain")) {
			return analog_gain;
		}
		if (!strcmp(pchSettingsKey, "ipd")) {
			// Inform the SteamVR driver we have 0 ipd (in case) it factors this into the eye matrix.
			return 0.f;
		}
	}
	return 0.0;
}

// Driver requires a few string settings to initialize properly
void
Settings::GetString(const char *pchSection,
                    const char *pchSettingsKey,
                    char *pchValue,
                    uint32_t unValueLen,
                    vr::EVRSettingsError *peError)
{
	U_LOG_IFL_T(context->log_level, "[settings] GetString %s/%s", pchSection, pchSettingsKey);

	if (peError)
		*peError = vr::VRSettingsError_None;

	auto get_string = [pchSection, pchSettingsKey](const JSONNode &root) -> std::optional<std::string> {
		JSONNode section = root[pchSection];
		if (!section.isValid())
			return std::nullopt;

		JSONNode value = section[pchSettingsKey];
		if (!value.isValid() || !value.isString())
			return std::nullopt;

		return std::optional(value.asString());
	};

	std::optional value = get_string(driver_defaults);
	if (!value.has_value())
		value = get_string(steamvr_settings);

	if (value.has_value()) {
		if (unValueLen > value->size())
			std::strncpy(pchValue, value->c_str(), value->size() + 1);
	} else if (peError)
		*peError = vr::VRSettingsError_ReadFailed;
}

void
Settings::RemoveSection(const char *pchSection, vr::EVRSettingsError *peError)
{}

void
Settings::RemoveKeyInSection(const char *pchSection, const char *pchSettingsKey, vr::EVRSettingsError *peError)
{}
// NOLINTEND(bugprone-easily-swappable-parameters)
