/*
 * WiVRn VR streaming
 * Copyright (C) 2024  Guillaume Meunier <guillaume.meunier@centraliens.net>
 *
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

#include "settings.h"

#include "escape_string.h"
#include "gui_config.h"
#include "utils/flatpak.h"
#include "wivrn_config.h"
#include "wivrn_server.h"
#include <QList>
#include <QObject>
#include <algorithm>
#include <cassert>
#include <cmath>
#include <fcntl.h>
#include <nlohmann/json.hpp>
#include <qqmlintegration.h>
#include <unistd.h>

namespace
{
const std::vector<std::pair<Settings::encoder_name, std::string>> encoder_ids{
        {Settings::encoder_name::Nvenc, "nvenc"},
        {Settings::encoder_name::Vaapi, "vaapi"},
        {Settings::encoder_name::X264, "x264"},
        {Settings::encoder_name::Vulkan, "vulkan"},
        {Settings::encoder_name::PyroWave, "pyrowave"},
};

const std::vector<std::tuple<Settings::video_codec, std::string>> codec_ids{
        {Settings::video_codec::H264, "h264"},
        {Settings::video_codec::H264, "avc"},
        {Settings::video_codec::H265, "h265"},
        {Settings::video_codec::H265, "hevc"},
        {Settings::video_codec::Av1, "av1"},
        {Settings::video_codec::Av1, "AV1"},
        {Settings::video_codec::PyroWave, "pyrowave"},
};

bool can10bit(Settings::video_codec c)
{
	switch (c)
	{
		case Settings::CodecAuto:
		case Settings::H264:
			return false;
		case Settings::H265:
		case Settings::Av1:
		case Settings::PyroWave:
			return true;
	}
	return false;
}
} // namespace

Settings::encoder_name Settings::encoder_id_from_string(std::string_view s)
{
	for (auto & [i, j]: encoder_ids)
	{
		if (j == s)
			return i;
	}
	return Settings::encoder_name::EncoderAuto;
}

Settings::video_codec Settings::codec_id_from_string(std::string_view s)
{
	for (auto & [i, j]: codec_ids)
	{
		if (j == s)
			return i;
	}
	return Settings::video_codec::CodecAuto;
}

const std::string & Settings::encoder_from_id(Settings::encoder_name id)
{
	static const std::string default_value = "auto";

	for (auto & [i, j]: encoder_ids)
	{
		if (i == id)
			return j;
	}

	return default_value;
}

const std::string & Settings::codec_from_id(Settings::video_codec id)
{
	static const std::string default_value = "auto";

	for (auto & [i, j]: codec_ids)
	{
		if (i == id)
			return j;
	}

	return default_value;
}

void Settings::emitAllChanged()
{
	simpleConfigChanged();
	encoderChanged();
	codecChanged();
	tenbitChanged();
	tcpOnlyChanged();
	applicationChanged();
	openvrChanged();
	debugGuiChanged();
	steamVrLhChanged();
	lhMaxExtrapolationEnabledChanged();
	lhMaxExtrapolationChanged();
	lhStickDeadzoneChanged();
	hidForwardingChanged();
	portChanged();
	hostnameChanged();
	pyrowaveEnabledChanged();
	pyrowaveFoveaRawSizeChanged();
	pyrowaveFoveaFeatherChanged();
	pyrowaveCpdNyquistChanged();
	pyrowaveChromaCpdScaleChanged();
	pyrowaveFoveaDebugBoxChanged();
}

void Settings::load(const wivrn_server * server)
{
	// Encoders configuration
	try
	{
		auto conf = server->jsonConfiguration();
		m_jsonSettings = nlohmann::json::parse(conf.toUtf8());
		m_originalSettings = m_jsonSettings;
		if (not m_jsonSettings.is_object())
			m_jsonSettings = nlohmann::json::object();
		emitAllChanged();
	}
	catch (std::exception & e)
	{
		qWarning() << "Cannot read configuration: " << e.what();
		m_jsonSettings = nlohmann::json::object();
		emitAllChanged();
		return;
	}
}

static Settings::encoder_name encoder_for_item(const nlohmann::json & item)
{
	if (item.is_string())
		return Settings::encoder_id_from_string(std::string(item));
	if (item.is_object())
	{
		if (auto i = item.find("encoder"); i != item.end())
			return Settings::encoder_id_from_string(std::string(*i));
	}
	return Settings::encoder_name::EncoderAuto;
}

static Settings::video_codec codec_for_item(const nlohmann::json & item)
{
	if (item.is_object())
	{
		if (auto i = item.find("codec"); i != item.end())
			return Settings::codec_id_from_string(std::string(*i));
	}
	return Settings::video_codec::CodecAuto;
}

bool Settings::simpleConfig() const
{
	// Simple configuration: either unset, single encoder or all encoders + codecs are the same
	try
	{
		auto it = m_jsonSettings.find("encoder");
		if (it == m_jsonSettings.end() or it->is_object() or it->is_string())
			return true;
		std::optional<encoder_name> encoder;
		std::optional<video_codec> codec;
		for (const auto & item: *it)
		{
			auto e = encoder_for_item(item);
			if (encoder and e != encoder)
				return false;
			encoder = e;

			auto c = codec_for_item(item);
			if (codec and c != codec)
				return false;
			codec = c;
		}
		return true;
	}
	catch (...)
	{
		return false;
	}
}

Settings::encoder_name Settings::encoder() const
{
	try
	{
		auto it = m_jsonSettings.find("encoder");
		if (it == m_jsonSettings.end())
			return encoder_name::EncoderAuto;
		if (it->is_array() and it->size())
			it = it->begin();
		return encoder_for_item(*it);
	}
	catch (...)
	{
	}
	return encoder_name::EncoderAuto;
}

void Settings::set_encoder(const encoder_name & value)
{
	if (value == encoder())
		return;
	auto old_codec = codec();
	switch (value)
	{
		case EncoderAuto:
			m_jsonSettings.erase("encoder");
			break;
		case Nvenc:
		case Vaapi:
		case X264:
		case Vulkan:
		case PyroWave:
			m_jsonSettings["encoder"] = encoder_from_id(value);
			break;
	}
	encoderChanged();
	pyrowaveEnabledChanged();
	if (not can10bit())
		set_tenbit(false);
	if (old_codec != codec())
		codecChanged();
	simpleConfigChanged();
}

Settings::video_codec Settings::codec() const
{
	try
	{
		auto it = m_jsonSettings.find("encoder");
		if (it == m_jsonSettings.end())
			return video_codec::CodecAuto;
		if (it->is_array() and it->size())
			it = it->begin();
		return codec_for_item(*it);
	}
	catch (...)
	{
	}
	return video_codec::CodecAuto;
}

void Settings::set_codec(const video_codec & value)
{
	auto old = codec();
	auto it = m_jsonSettings.find("encoder");
	if (it == m_jsonSettings.end())
		return;

	if (it->is_string())
	{
		m_jsonSettings["encoder"] = nlohmann::json::object({
		        {"encoder", *it},
		        {"codec", codec_from_id(value)},
		});
	}

	if (it->is_object())
	{
		if (value == CodecAuto)
		{
			if (auto encoder = it->find("encoder"); encoder != it->end())
				*it = *encoder;
			else
				m_jsonSettings.erase("encoder");
		}
		else
			(*it)["codec"] = codec_from_id(value);
	}
	else if (it->is_array())
	{
		for (auto & item: *it)
		{
			if (it->is_string())
			{
				item = nlohmann::json::object({
				        {"encoder", item},
				        {"codec", codec_from_id(value)},
				});
				continue;
			}
			if (not item.is_object())
				continue;
			if (value == CodecAuto)
				item.erase("codec");
			else
				item["codec"] = codec_from_id(value);
		}
	}
	if (value != old)
	{
		if (::can10bit(value) != ::can10bit(old))
			set_tenbit(::can10bit(value));
		codecChanged();
	}
}

bool Settings::tenbit() const
{
	try
	{
		return m_jsonSettings.value("bit-depth", 8) == 10;
	}
	catch (...)
	{}
	return false;
}

void Settings::set_tenbit(const bool & value)
{
	auto old = tenbit();
	if (codec() == CodecAuto)
		m_jsonSettings.erase("bit-depth");
	else
		m_jsonSettings["bit-depth"] = value ? 10 : 8;
	if (value != old)
		tenbitChanged();
}

QString Settings::application() const
{
	// Automatically started application
	try
	{
		std::vector<std::string> application;
		auto it = m_jsonSettings.find("application");
		if (it == m_jsonSettings.end())
			return "";
		if (it->is_array())
			application = *it;
		else if (it->is_string())
			application.push_back(*it);

		return escape_string(application);
	}
	catch (...)
	{
		return "";
	}
}

void Settings::set_application(const QString & value)
{
	auto old = application();
	if (value.isEmpty())
		m_jsonSettings.erase("application");
	else
		m_jsonSettings["application"] = unescape_string(value);
	if (old != value)
		applicationChanged();
}

bool Settings::hidForwarding() const
{
	auto it = m_jsonSettings.find("hid-forwarding");
	if (it != m_jsonSettings.end() and it->is_boolean())
		return *it;
	return false;
}

void Settings::set_hidForwarding(const bool & value)
{
	auto old = hidForwarding();
	m_jsonSettings["hid-forwarding"] = value;
	if (old != value)
		hidForwardingChanged();
}

bool Settings::debugGui() const
{
	// Advanced options (debug window, steamvr_lh)
	auto it = m_jsonSettings.find("debug-gui");
	if (it != m_jsonSettings.end() and it->is_boolean())
		return *it;
	return false;
}

void Settings::set_debugGui(const bool & value)
{
	auto old = debugGui();
	m_jsonSettings["debug-gui"] = value;
	if (old != value)
		debugGuiChanged();
}

bool Settings::steamVrLh() const
{
	auto it = m_jsonSettings.find("use-steamvr-lh");
	if (it != m_jsonSettings.end() and it->is_boolean())
		return *it;
	return false;
}

void Settings::set_steamVrLh(const bool & value)
{
	auto old = steamVrLh();
	m_jsonSettings["use-steamvr-lh"] = value;
	if (old != value)
		steamVrLhChanged();
}

bool Settings::lhMaxExtrapolationEnabled() const
{
	auto it = m_jsonSettings.find("lh-max-extrapolation");
	return it != m_jsonSettings.end() and it->is_number();
}

int64_t Settings::lhMaxExtrapolation() const
{
	auto it = m_jsonSettings.find("lh-max-extrapolation");
	if (it != m_jsonSettings.end() and it->is_number())
		return static_cast<int64_t>(*it);
	return 50;
}

void Settings::set_lhMaxExtrapolation(const int64_t & value)
{
	auto old = lhMaxExtrapolation();
	if (value != -1)
	{
		m_jsonSettings["lh-max-extrapolation"] = value;
	}
	else
	{
		m_jsonSettings.erase("lh-max-extrapolation");
	}

	if (old != value)
	{
		lhMaxExtrapolationEnabledChanged();
		lhMaxExtrapolationChanged();
	}
}

float Settings::lhStickDeadzone() const
{
	auto it = m_jsonSettings.find("lh-stick-deadzone");
	if (it != m_jsonSettings.end() and it->is_number())
		return static_cast<float>(*it);
	return 0.0f;
}

void Settings::set_lhStickDeadzone(const float & value)
{
	auto old = lhStickDeadzone();
	m_jsonSettings["lh-stick-deadzone"] = value;
	if (old != value)
		lhStickDeadzoneChanged();
}

bool Settings::tcpOnly() const
{
	auto it = m_jsonSettings.find("tcp-only");
	if (it != m_jsonSettings.end() and it->is_boolean())
		return *it;
	return false;
}

void Settings::set_tcpOnly(const bool & value)
{
	auto old = tcpOnly();
	m_jsonSettings["tcp-only"] = value;
	if (old != value)
		tcpOnlyChanged();
}

int Settings::port() const
{
	auto it = m_jsonSettings.find("port");
	if (it != m_jsonSettings.end() and it->is_number_integer())
		return *it;
	return wivrn::default_port;
}

void Settings::set_port(const int & value)
{
	auto old = port();
	m_jsonSettings["port"] = value;
	if (old != value)
		portChanged();
}

QString Settings::hostname() const
{
	if (auto it = m_jsonSettings.find("hostname"); it != m_jsonSettings.end() and it->is_string())
		return QString::fromStdString(*it);
	return "";
}

void Settings::set_hostname(const QString & value)
{
	auto old = hostname();
	if (value == "")
		m_jsonSettings.erase("hostname");
	else
		m_jsonSettings["hostname"] = value.toStdString();
	if (old != value)
		hostnameChanged();
}

QString Settings::openvr() const
{
	// OpenVR compat library
	if (auto it = m_jsonSettings.find("openvr-compat-path"); it != m_jsonSettings.end())
	{
		if (it->is_null())
			return "-";
		if (it->is_string())
			return QString::fromStdString(*it);
	}
	return "";
}

void Settings::set_openvr(const QString & value)
{
	auto old = openvr();
	if (value == "-")
		m_jsonSettings["openvr-compat-path"] = nullptr;
	else if (value == "")
		m_jsonSettings.erase("openvr-compat-path");
	else
		m_jsonSettings["openvr-compat-path"] = value.toStdString();
	if (old != value)
		openvrChanged();
}

QList<Settings::video_codec> Settings::allowedCodecs() const
{
	switch (encoder())
	{
		case encoder_name::EncoderAuto:
			return {video_codec::CodecAuto};
		case encoder_name::Nvenc:
		case encoder_name::Vaapi:
			return {
			        video_codec::CodecAuto,
			        video_codec::H264,
			        video_codec::H265,
			        video_codec::Av1,
			};
		case encoder_name::Vulkan:
			return {
			        video_codec::CodecAuto,
			        video_codec::H264,
			        video_codec::H265,
			};
		case encoder_name::X264:
			return {
			        video_codec::H264,
			};
		case encoder_name::PyroWave:
			return {
			        video_codec::PyroWave,
			};
	}
	return {video_codec::CodecAuto};
}

bool Settings::can10bit() const
{
	return ::can10bit(codec());
}

void Settings::save(wivrn_server * server)
{
	server->setJsonConfiguration(QString::fromStdString(m_jsonSettings.dump(2)));
	if (m_jsonSettings != m_originalSettings)
		settingsChanged();
}

void Settings::restore_defaults()
{
	m_jsonSettings.erase("encoder");
	m_jsonSettings.erase("application");
	m_jsonSettings.erase("hid-forwarding");
	m_jsonSettings.erase("debug-gui");
	m_jsonSettings.erase("use-steamvr-lh");
	m_jsonSettings.erase("lh-stick-deadzone");
	m_jsonSettings.erase("tcp-only");
	m_jsonSettings.erase("application");
	m_jsonSettings.erase("port");
	m_jsonSettings.erase("hostname");
	emitAllChanged();
}

std::optional<std::string> Settings::pyrowave_option(const char * key) const
{
	try
	{
		auto it = m_jsonSettings.find("encoder");
		if (it == m_jsonSettings.end())
			return std::nullopt;
		const nlohmann::json * item = &(*it);
		if (item->is_array() and not item->empty())
			item = &(*item->begin());
		if (not item->is_object())
			return std::nullopt;
		auto opts = item->find("options");
		if (opts == item->end() or not opts->is_object())
			return std::nullopt;
		auto val = opts->find(key);
		if (val == opts->end())
			return std::nullopt;
		if (val->is_string())
			return val->get<std::string>();
		if (val->is_number())
			return val->dump();
	}
	catch (...)
	{
	}
	return std::nullopt;
}

void Settings::set_pyrowave_option(const char * key, const std::string & value)
{
	auto it = m_jsonSettings.find("encoder");
	if (it == m_jsonSettings.end())
	{
		m_jsonSettings["encoder"] = nlohmann::json::object({
		        {"encoder", encoder_from_id(encoder_name::PyroWave)},
		        {"codec", codec_from_id(video_codec::PyroWave)},
		        {"options", nlohmann::json::object({{key, value}})},
		});
		encoderChanged();
		codecChanged();
		pyrowaveEnabledChanged();
		simpleConfigChanged();
		return;
	}
	if (it->is_string())
	{
		*it = nlohmann::json::object({
		        {"encoder", *it},
		        {"options", nlohmann::json::object({{key, value}})},
		});
	}
	else if (it->is_object())
	{
		(*it)["options"][key] = value;
	}
	else if (it->is_array())
	{
		for (auto & item: *it)
		{
			if (item.is_string())
			{
				item = nlohmann::json::object({
				        {"encoder", item},
				        {"options", nlohmann::json::object({{key, value}})},
				});
			}
			else if (item.is_object())
			{
				item["options"][key] = value;
			}
		}
	}
}

bool Settings::pyrowaveEnabled() const
{
	return encoder() == encoder_name::PyroWave or codec() == video_codec::PyroWave;
}

void Settings::set_pyrowaveEnabled(const bool & value)
{
	if (value == pyrowaveEnabled())
		return;
	if (value)
	{
		auto it = m_jsonSettings.find("encoder");
		if (it != m_jsonSettings.end() and it->is_object())
		{
			(*it)["encoder"] = encoder_from_id(encoder_name::PyroWave);
			(*it)["codec"] = codec_from_id(video_codec::PyroWave);
		}
		else
		{
			m_jsonSettings["encoder"] = nlohmann::json::object({
			        {"encoder", encoder_from_id(encoder_name::PyroWave)},
			        {"codec", codec_from_id(video_codec::PyroWave)},
			});
		}
	}
	else
	{
		m_jsonSettings.erase("encoder");
	}
	encoderChanged();
	codecChanged();
	pyrowaveEnabledChanged();
	simpleConfigChanged();
}

int Settings::pyrowaveFoveaRawSize() const
{
	if (auto v = pyrowave_option("fovea_raw_size"))
	{
		try { return std::clamp(std::stoi(*v), 0, 1024) & ~1; } catch (...) {}
	}
	return 256;
}

void Settings::set_pyrowaveFoveaRawSize(const int & value)
{
	const int clamped = std::clamp(value, 0, 1024) & ~1;
	if (clamped == pyrowaveFoveaRawSize())
		return;
	set_pyrowave_option("fovea_raw_size", std::to_string(clamped));
	pyrowaveFoveaRawSizeChanged();
}

int Settings::pyrowaveFoveaFeather() const
{
	if (auto v = pyrowave_option("fovea_feather"))
	{
		try { return std::clamp(std::stoi(*v), 0, 64); } catch (...) {}
	}
	return 16;
}

void Settings::set_pyrowaveFoveaFeather(const int & value)
{
	const int clamped = std::clamp(value, 0, 64);
	if (clamped == pyrowaveFoveaFeather())
		return;
	set_pyrowave_option("fovea_feather", std::to_string(clamped));
	pyrowaveFoveaFeatherChanged();
}

double Settings::pyrowaveCpdNyquist() const
{
	if (auto v = pyrowave_option("cpd_nyquist"))
	{
		try { return std::clamp(std::stod(*v), 4.0, 64.0); } catch (...) {}
	}
	return 22.0;
}

void Settings::set_pyrowaveCpdNyquist(const double & value)
{
	const double clamped = std::clamp(value, 4.0, 64.0);
	if (std::abs(clamped - pyrowaveCpdNyquist()) < 1e-3)
		return;
	set_pyrowave_option("cpd_nyquist", QString::number(clamped, 'f', 2).toStdString());
	pyrowaveCpdNyquistChanged();
}

double Settings::pyrowaveChromaCpdScale() const
{
	if (auto v = pyrowave_option("chroma_cpd_scale"))
	{
		try { return std::clamp(std::stod(*v), 0.5, 4.0); } catch (...) {}
	}
	return 1.25;
}

void Settings::set_pyrowaveChromaCpdScale(const double & value)
{
	const double clamped = std::clamp(value, 0.5, 4.0);
	if (std::abs(clamped - pyrowaveChromaCpdScale()) < 1e-3)
		return;
	set_pyrowave_option("chroma_cpd_scale", QString::number(clamped, 'f', 2).toStdString());
	pyrowaveChromaCpdScaleChanged();
}

bool Settings::pyrowaveFoveaDebugBox() const
{
	if (auto v = pyrowave_option("fovea_debug_box"))
		return (*v == "1" || *v == "true" || *v == "True");
	return false;
}

void Settings::set_pyrowaveFoveaDebugBox(const bool & value)
{
	if (value == pyrowaveFoveaDebugBox())
		return;
	set_pyrowave_option("fovea_debug_box", value ? "1" : "0");
	pyrowaveFoveaDebugBoxChanged();
}

void Settings::reset_pyrowave_defaults()
{
	if (auto it = m_jsonSettings.find("encoder"); it != m_jsonSettings.end())
	{
		auto erase_opts = [](nlohmann::json & obj) {
			if (not obj.is_object())
				return;
			if (auto opts = obj.find("options"); opts != obj.end() and opts->is_object())
			{
				opts->erase("fovea_raw_size");
				opts->erase("fovea_feather");
				opts->erase("cpd_nyquist");
				opts->erase("chroma_cpd_scale");
				opts->erase("fovea_debug_box");
				if (opts->empty())
					obj.erase("options");
			}
		};
		if (it->is_object())
			erase_opts(*it);
		else if (it->is_array())
		{
			for (auto & item: *it)
				erase_opts(item);
		}
	}
	pyrowaveFoveaRawSizeChanged();
	pyrowaveFoveaFeatherChanged();
	pyrowaveCpdNyquistChanged();
	pyrowaveChromaCpdScaleChanged();
	pyrowaveFoveaDebugBoxChanged();
}

bool Settings::flatpak() const
{
	return wivrn::is_flatpak();
}

int Settings::default_port() const
{
	return wivrn::default_port;
}

bool Settings::debug_gui() const
{
#if WIVRN_FEATURE_DEBUG_GUI
	return true;
#else
	return false;
#endif
}
bool Settings::steamvr_lh() const
{
#if WIVRN_FEATURE_STEAMVR_LIGHTHOUSE
	return true;
#else
	return false;
#endif
}
bool Settings::hid_forwarding() const
{
	// only called from the UI thread → no locking needed
	static std::optional<bool> can_open_uinput;
	if (can_open_uinput.has_value())
		return can_open_uinput.value();

	can_open_uinput = false;
	constexpr std::array paths = {"/dev/uinput", "/dev/input/uinput"};
	for (const char * p: paths)
	{
		int fd = ::open(p, O_WRONLY | O_NONBLOCK);
		if (fd >= 0)
		{
			::close(fd);
			can_open_uinput = true;
			break;
		}
	}
	return can_open_uinput.value();
}

#include "moc_settings.cpp"
