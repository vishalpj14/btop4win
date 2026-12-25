// SPDX-License-Identifier: Apache-2.0
//
// Spotify now playing box for btop4win.
//
// The song comes from Windows' own media controls (the same source as the volume flyout), so there is no login.
// Synced lyrics come from https://lrclib.net. Both are read in background threads, draw() only shows the result.

#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Foundation.Collections.h>
#include <winrt/Windows.Data.Json.h>
#include <winrt/Windows.Graphics.Imaging.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.Web.Http.h>
#include <winrt/Windows.Web.Http.Filters.h>
#include <winrt/Windows.Web.Http.Headers.h>
#pragma comment(lib, "windowsapp.lib")

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <iostream>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <string_view>
#include <thread>
#include <utility>

#include <btop_shared.hpp>
#include <btop_config.hpp>
#include <btop_draw.hpp>
#include <btop_theme.hpp>
#include <btop_tools.hpp>

namespace Spotify {
	string box;
	int x = 1, y = 1, width = min_width, height = min_height;
	bool redraw = true;
	atomic<bool> shown(false);

	namespace {
		using namespace std::chrono_literals;
		using steady = std::chrono::steady_clock;
		namespace Media = winrt::Windows::Media::Control;
		namespace Imaging = winrt::Windows::Graphics::Imaging;
		namespace Http = winrt::Windows::Web::Http;
		namespace Json = winrt::Windows::Data::Json;

		struct Color {
			int r = 0, g = 0, b = 0;
		};
		using Colors = std::optional<std::pair<Color, Color>>;

		struct Lyric {
			long long start = 0; // milliseconds
			string text;
		};
		using Lyrics = std::shared_ptr<const vector<Lyric>>;

		struct Song {
			string title, artist, album;
			long long duration = 0; // milliseconds
			bool operator==(const Song&) const = default;
			bool same_track(const Song& other) const {
				return title == other.title and artist == other.artist and album == other.album;
			}
		};

		enum class Status { starting, idle, ok, error };

		struct State {
			Status status = Status::starting;
			Song song;
			bool playing = false;
			long long position = 0;  // milliseconds, at the time <read_at>
			steady::time_point read_at;
			Colors colors;
			Song lyrics_for;
			Lyrics lyrics;           // empty pointer until the lookup is done
		};

		struct Shared_state {
			std::mutex mutex;
			std::condition_variable wake;
			State state;
			Song wanted;             // song to find lyrics for
		};

		//* Never destroyed, the detached threads can outlive static objects at exit
		Shared_state& shared() {
			static auto* instance = new Shared_state;
			return *instance;
		}

		//? ------------------------------------------------- Helpers ---------------------------------------------------

		//* Result of a Windows Runtime operation, throws if it takes longer than <limit>
		template <typename T>
		auto result(const T& operation, const std::chrono::seconds limit) {
			if (operation.wait_for(limit) == winrt::Windows::Foundation::AsyncStatus::Started) {
				operation.Cancel();
				throw std::runtime_error("Timed out");
			}
			return operation.GetResults();
		}

		//* One line of UTF-8, without control, formatting or escape characters
		string clean(const std::wstring_view str) {
			std::wstring out;
			for (const wchar_t c : str) {
				if (c < 0x20 or (c >= 0x7F and c < 0xA0) or c == 0x2028 or c == 0x2029 or c == L' ') {
					if (not out.empty() and out.back() != L' ') out += L' ';
				}
				//? U+200C and U+200D are needed by Indic scripts
				else if (c == 0xAD or c == 0x200B or c == 0x200E or c == 0x200F or (c >= 0x202A and c <= 0x202E)
					or (c >= 0x2060 and c <= 0x206F) or c == 0xFEFF) continue;
				else out += c;
			}
			if (not out.empty() and out.back() == L' ') out.pop_back();
			return winrt::to_string(out);
		}

		std::wstring lower(const std::wstring_view str) {
			std::wstring out(str);
			if (not out.empty())
				LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, str.data(), static_cast<int>(str.size()),
					out.data(), static_cast<int>(out.size()), nullptr, nullptr, 0);
			return out;
		}

		std::wstring lower(const string& str) {
			return lower(std::wstring_view(winrt::to_hstring(str)));
		}

		//? ----------------------------------------------- Album colors ------------------------------------------------

		//* Same hue, but light enough for a dark terminal
		Color readable(const std::array<double, 3>& rgb) {
			const double r = rgb[0] / 255, g = rgb[1] / 255, b = rgb[2] / 255;
			const double high = std::max({r, g, b}), low = std::min({r, g, b}), diff = high - low;
			const double light = (high + low) / 2;
			double hue = 0, sat = 0;
			if (diff > 0) {
				sat = light <= 0.5 ? diff / (high + low) : diff / (2 - high - low);
				hue = high == r ? (g - b) / diff : high == g ? 2 + (b - r) / diff : 4 + (r - g) / diff;
				if (hue < 0) hue += 6;
			}
			const double l = std::clamp(light, 0.55, 0.8);
			const double chroma = (1 - std::abs(2 * l - 1)) * sat;
			const double mid = chroma * (1 - std::abs(std::fmod(hue, 2) - 1)), base = l - chroma / 2;
			const std::array<std::array<double, 3>, 6> parts = {{
				{chroma, mid, 0}, {mid, chroma, 0}, {0, chroma, mid}, {0, mid, chroma}, {mid, 0, chroma}, {chroma, 0, mid}
			}};
			const auto& part = parts.at(std::min(5, static_cast<int>(hue)));
			const auto to_int = [&](const double v) { return std::clamp(static_cast<int>(std::lround((v + base) * 255)), 0, 255); };
			return {to_int(part[0]), to_int(part[1]), to_int(part[2])};
		}

		//* The two most prominent colors of an image, <pixels> is RGBA
		std::pair<Color, Color> cover_colors(const uint8_t* pixels, const size_t count) {
			struct Bin { double weight = 0; std::array<double, 3> sum{}; };
			std::array<Bin, 12> bins;
			for (size_t i = 0; i < count; ++i, pixels += 4) {
				const std::array<double, 3> rgb = {(double)pixels[0], (double)pixels[1], (double)pixels[2]};
				const double high = std::max({rgb[0], rgb[1], rgb[2]}), diff = high - std::min({rgb[0], rgb[1], rgb[2]});
				const double sat = high > 0 ? diff / high : 0, value = high / 255;
				if (sat < 0.2 or value < 0.15) continue; // greys and near black have no useful hue
				double hue = high == rgb[0] ? (rgb[1] - rgb[2]) / diff
					: high == rgb[1] ? 2 + (rgb[2] - rgb[0]) / diff : 4 + (rgb[0] - rgb[1]) / diff;
				if (hue < 0) hue += 6;
				auto& bin = bins.at(static_cast<int>(hue * 2) % 12);
				const double weight = sat * value;
				bin.weight += weight;
				for (int n = 0; n < 3; ++n) bin.sum[n] += rgb[n] * weight;
			}

			std::array<int, 12> order;
			std::iota(order.begin(), order.end(), 0);
			std::ranges::stable_sort(order, [&](const int a, const int b) { return bins[a].weight > bins[b].weight; });
			const auto average = [&](const int i) {
				auto rgb = bins[i].sum;
				for (auto& c : rgb) c /= bins[i].weight;
				return rgb;
			};

			const auto& top = bins[order[0]];
			if (top.weight < 20) return {{0xa0, 0xa0, 0xa0}, {0xe0, 0xe0, 0xe0}}; // black and white cover
			auto first = average(order[0]);
			for (const int i : order) {
				const int apart = std::min((i - order[0] + 12) % 12, (order[0] - i + 12) % 12);
				if (apart > 1 and bins[i].weight > top.weight * 0.1) return {readable(first), readable(average(i))};
			}
			auto second = first;
			for (auto& c : second) c += (255 - c) * 0.6;
			return {readable(first), readable(second)};
		}

		Colors read_cover(const Media::GlobalSystemMediaTransportControlsSessionMediaProperties& properties) {
			const auto thumbnail = properties.Thumbnail();
			if (not thumbnail) return {};
			constexpr uint32_t size = 48;
			const auto stream = result(thumbnail.OpenReadAsync(), 5s);
			const auto decoder = result(Imaging::BitmapDecoder::CreateAsync(stream), 5s);
			Imaging::BitmapTransform transform;
			transform.ScaledWidth(size);
			transform.ScaledHeight(size);
			transform.InterpolationMode(Imaging::BitmapInterpolationMode::Fant);
			const auto data = result(decoder.GetPixelDataAsync(Imaging::BitmapPixelFormat::Rgba8, Imaging::BitmapAlphaMode::Ignore,
				transform, Imaging::ExifOrientationMode::IgnoreExifOrientation, Imaging::ColorManagementMode::DoNotColorManage), 5s);
			const auto pixels = data.DetachPixelData();
			return cover_colors(pixels.data(), pixels.size() / 4);
		}

		//? -------------------------------------------------- Lyrics ---------------------------------------------------

		//* Parse text in LRC format
		vector<Lyric> parse_lrc(std::wstring_view text) {
			vector<Lyric> lyrics;
			long long offset = 0;
			while (not text.empty()) {
				const auto end = text.find(L'\n');
				auto line = text.substr(0, end);
				text.remove_prefix(end == text.npos ? text.size() : end + 1);

				vector<long long> starts;
				while (true) {
					const auto open = line.find_first_not_of(L" \t\r");
					if (open == line.npos or line[open] != L'[') break;
					const auto close = line.find(L']', open);
					if (close == line.npos) break;
					const string tag = winrt::to_string(line.substr(open + 1, close - open - 1));
					if (starts.empty() and Tools::str_to_lower(tag.substr(0, 7)) == "offset:") {
						const auto from = tag.find_first_not_of(" +", 7);
						if (from != string::npos) std::from_chars(tag.data() + from, tag.data() + tag.size(), offset);
						break;
					}
					//? Minutes:seconds with an optional fraction, anything else belongs to the text
					const char* pos = tag.data();
					const char* const last = pos + tag.size();
					long long minutes = 0, seconds = 0, fraction = 0;
					auto part = std::from_chars(pos, last, minutes);
					if (part.ec != std::errc{} or part.ptr == last or *part.ptr != ':') break;
					part = std::from_chars(part.ptr + 1, last, seconds);
					if (part.ec != std::errc{}) break;
					if (part.ptr != last) {
						if (*part.ptr != '.' and *part.ptr != ':') break;
						string digits(part.ptr + 1, last);
						if (digits.empty() or digits.find_first_not_of("0123456789") != string::npos) break;
						digits.resize(3, '0');
						std::from_chars(digits.data(), digits.data() + 3, fraction);
					}
					starts.push_back((minutes * 60 + seconds) * 1000 + fraction);
					line.remove_prefix(close + 1);
				}
				for (const auto start : starts) lyrics.push_back({start, clean(line)});
			}
			for (auto& line : lyrics) line.start = std::max(0LL, line.start - offset);
			std::ranges::stable_sort(lyrics, {}, &Lyric::start);
			return lyrics;
		}

		//* GET request to lrclib, returns null if nothing was found
		Json::IJsonValue lrclib(const std::wstring& path, const vector<std::pair<std::wstring, string>>& query) {
			static const Http::HttpClient client = [] {
				Http::Filters::HttpBaseProtocolFilter filter;
				filter.AllowUI(false);
				Http::HttpClient c(filter);
				c.DefaultRequestHeaders().UserAgent().ParseAdd(L"btop-spotify/1.0");
				return c;
			}();
			std::wstring url = L"https://lrclib.net/api/" + path;
			for (bool first = true; const auto& [key, value] : query) {
				url += (first ? L"?" : L"&") + key + L"=" + winrt::Windows::Foundation::Uri::EscapeComponent(winrt::to_hstring(value));
				first = false;
			}
			const auto response = result(client.GetAsync(winrt::Windows::Foundation::Uri(url)), 20s);
			if (response.StatusCode() == Http::HttpStatusCode::NotFound) return nullptr;
			response.EnsureSuccessStatusCode();
			const auto body = result(response.Content().ReadAsBufferAsync(), 20s);
			return Json::JsonValue::Parse(winrt::to_hstring(
				std::string_view(reinterpret_cast<const char*>(body.data()), body.Length())));
		}

		std::wstring json_text(const Json::JsonObject& object, const wchar_t* key) {
			const auto value = object.TryLookup(key);
			return value and value.ValueType() == Json::JsonValueType::String ? std::wstring(value.GetString()) : L"";
		}

		double json_number(const Json::JsonObject& object, const wchar_t* key) {
			const auto value = object.TryLookup(key);
			return value and value.ValueType() == Json::JsonValueType::Number ? value.GetNumber() : 0;
		}

		//* Synced lyrics of a song, empty if there are none
		vector<Lyric> find_lyrics(const Song& song) {
			const double length = song.duration / 1000.0;
			const auto album = lower(song.album);

			//? Several artists can be joined to one text, but a comma can also be part of a name
			const string first_artist = song.artist.substr(0, song.artist.find(", "));
			vector<std::wstring> artists = {lower(song.artist)};
			for (size_t pos = 0; first_artist != song.artist and pos != string::npos;) {
				const auto end = song.artist.find(", ", pos);
				if (const auto name = song.artist.substr(pos, end - pos); not name.empty()) artists.push_back(lower(name));
				pos = end == string::npos ? end : end + 2;
			}
			const auto same_artist = [&](const std::wstring& by) {
				return std::ranges::any_of(artists, [&](const auto& a) { return by.find(a) != by.npos or a.find(by) != a.npos; });
			};

			for (const auto& artist : {song.artist, first_artist}) {
				if (const auto exact = lrclib(L"get", {{L"track_name", song.title}, {L"artist_name", artist},
					{L"album_name", song.album}, {L"duration", std::to_string(std::lround(length))}})) {
					if (const auto text = json_text(exact.GetObject(), L"syncedLyrics"); not text.empty()) return parse_lrc(text);
				}
				if (first_artist == song.artist) break;
			}

			//? The full title goes first: a shortened one also finds versions in other languages
			string short_title = song.title;
			for (const string mark : {" -", " \xE2\x80\x93", " (", " ["}) {
				if (const auto pos = short_title.find(mark); pos != string::npos and pos > 0) short_title.resize(pos);
			}
			vector<vector<std::pair<std::wstring, string>>> queries;
			for (const auto& title : {song.title, short_title}) {
				queries.push_back({{L"track_name", title}, {L"artist_name", first_artist}});
				queries.push_back({{L"track_name", title}});
				if (short_title == song.title) break;
			}

			for (const auto& query : queries) {
				const auto hits = lrclib(L"search", query);
				if (not hits) continue;
				std::wstring best;
				std::pair<bool, double> best_score;
				for (const auto& value : hits.GetArray()) {
					const auto hit = value.GetObject();
					const auto text = json_text(hit, L"syncedLyrics"), by = lower(json_text(hit, L"artistName"));
					const double off = std::abs(json_number(hit, L"duration") - length);
					if (text.empty() or by.empty() or off > 3 or not same_artist(by)) continue;
					const std::pair score{lower(json_text(hit, L"albumName")) != album, off};
					if (best.empty() or score < best_score) {
						best = text;
						best_score = score;
					}
				}
				if (not best.empty()) return parse_lrc(best);
			}
			return {};
		}

		//? -------------------------------------------- Background threads ---------------------------------------------

		void lyrics_thread() {
			winrt::init_apartment();
			auto& s = shared();
			Song done;
			while (true) {
				Song song;
				{
					std::unique_lock lock(s.mutex);
					s.wake.wait(lock, [&] { return not s.wanted.title.empty() and s.wanted != done; });
					song = s.wanted;
					//? Skip songs that are being skipped, title and length also do not change at the same moment
					if (s.wake.wait_for(lock, 1s, [&] { return s.wanted != song; })) continue;
				}
				try {
					auto found = std::make_shared<const vector<Lyric>>(find_lyrics(song));
					std::lock_guard lock(s.mutex);
					s.state.lyrics_for = song;
					s.state.lyrics = std::move(found);
					done = song;
				}
				catch (...) {
					//? Lyrics are optional, try again in a minute or at the next song
					std::unique_lock lock(s.mutex);
					s.wake.wait_for(lock, 60s, [&] { return s.wanted != song; });
				}
			}
		}

		void media_thread() {
			winrt::init_apartment();
			auto& s = shared();
			Media::GlobalSystemMediaTransportControlsSessionManager manager{nullptr};
			Song last;
			winrt::hstring last_app;
			Colors colors;
			int cover_reads = 0, failures = 0;
			steady::time_point next_cover;
			winrt::Windows::Foundation::DateTime not_playing; // last time the song was seen paused

			while (true) {
				try {
					if (not manager) manager = result(Media::GlobalSystemMediaTransportControlsSessionManager::RequestAsync(), 5s);

					//? Desktop and Microsoft Store versions have different ids, but both contain the name
					Media::GlobalSystemMediaTransportControlsSession session{nullptr};
					for (const auto& found : manager.GetSessions()) {
						if (lower(std::wstring_view(found.SourceAppUserModelId())).find(L"spotify") != std::wstring::npos) {
							const bool playing = found.GetPlaybackInfo().PlaybackStatus()
								== Media::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
							//? The one playing is shown, else the one that was shown before
							if (playing or not session or found.SourceAppUserModelId() == last_app) session = found;
							if (playing) break;
						}
					}

					State state;
					state.status = Status::idle;
					if (session) {
						last_app = session.SourceAppUserModelId();
						const auto properties = result(session.TryGetMediaPropertiesAsync(), 5s);
						const auto timeline = session.GetTimelineProperties();
						const auto ms = [](const auto& t) { return std::chrono::duration_cast<std::chrono::milliseconds>(t).count(); };
						state.song = {clean(properties.Title()), clean(properties.Artist()), clean(properties.AlbumTitle()),
							std::max<long long>(0, ms(timeline.EndTime() - timeline.StartTime()))};
						state.playing = session.GetPlaybackInfo().PlaybackStatus()
							== Media::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
						state.position = ms(timeline.Position() - timeline.StartTime());
						//? Spotify reports its position every few seconds, Windows says when that was
						//? It can be from before a pause, that time must not be added
						const auto now = winrt::clock::now();
						const auto updated = timeline.LastUpdatedTime();
						if (not state.playing) not_playing = now;
						else if (not state.song.same_track(last)) not_playing = {};
						if (state.playing and updated.time_since_epoch().count() > 0)
							state.position += std::max<long long>(0, ms(now - std::max(updated, not_playing)));
						state.read_at = steady::now();

						if (not state.song.title.empty()) {
							state.status = Status::ok;
							//? The cover can arrive a bit later than the title
							if (not state.song.same_track(last)) {
								cover_reads = 0;
								next_cover = {};
							}
							if (cover_reads < 3 and steady::now() >= next_cover) {
								try { colors = read_cover(properties); }
								catch (...) { if (cover_reads == 0) colors.reset(); }
								next_cover = steady::now() + (cover_reads == 0 ? 1s : 4s);
								++cover_reads;
							}
							state.colors = colors;
							last = state.song;
						}
					}

					{
						std::lock_guard lock(s.mutex);
						state.lyrics_for = std::move(s.state.lyrics_for);
						state.lyrics = std::move(s.state.lyrics);
						const bool searchable = state.status == Status::ok and not state.song.artist.empty() and state.song.duration > 0;
						s.wanted = searchable ? state.song : Song{};
						s.state = std::move(state);
					}
					s.wake.notify_all();
					failures = 0;
				}
				catch (...) {
					manager = nullptr;
					if (++failures >= 5) {
						std::lock_guard lock(s.mutex);
						s.state.status = Status::error;
					}
				}
				std::this_thread::sleep_for(failures > 0 ? 2s : 500ms);
				while (not shown) std::this_thread::sleep_for(200ms);
			}
		}

		void start_threads() {
			static std::once_flag once;
			std::call_once(once, [] {
				std::thread(media_thread).detach();
				std::thread(lyrics_thread).detach();
			});
		}

		State read_state() {
			auto& s = shared();
			std::lock_guard lock(s.mutex);
			State state = s.state;
			if (state.lyrics_for != state.song) state.lyrics.reset();
			return state;
		}

		long long elapsed_ms(const State& state) {
			long long elapsed = state.position;
			if (state.playing)
				elapsed += std::chrono::duration_cast<std::chrono::milliseconds>(steady::now() - state.read_at).count();
			return std::clamp(elapsed, 0LL, std::max(0LL, state.song.duration));
		}

		//? --------------------------------------------------- Text ----------------------------------------------------

		//* Terminal columns used by a character
		int columns(const uint32_t c) {
			return (c >= 0x1100 and c <= 0x115F) or (c >= 0x2E80 and c <= 0xA4CF) or (c >= 0xAC00 and c <= 0xD7A3)
				or (c >= 0xF900 and c <= 0xFAFF) or (c >= 0xFE30 and c <= 0xFE6F) or (c >= 0xFF00 and c <= 0xFF60)
				or (c >= 0xFFE0 and c <= 0xFFE6) or (c >= 0x1F300 and c <= 0x1FAFF) or (c >= 0x20000 and c <= 0x3FFFD)
				? 2 : 1;
		}

		//* Cut <str> to fit in <space> columns and subtract the columns used from <space>
		string fit(const string& str, int& space) {
			size_t pos = 0;
			while (pos < str.size()) {
				const auto lead = static_cast<unsigned char>(str[pos]);
				const size_t len = lead < 0x80 ? 1 : lead < 0xE0 ? 2 : lead < 0xF0 ? 3 : 4;
				if (pos + len > str.size()) break;
				uint32_t c = len == 1 ? lead : lead & (0xFF >> (len + 1));
				for (size_t i = 1; i < len; ++i)
					c = (c << 6) | (static_cast<unsigned char>(str[pos + i]) & 0x3F);
				if (columns(c) > space) break;
				space -= columns(c);
				pos += len;
			}
			return str.substr(0, pos);
		}

		//* Split <str> at spaces into rows of at most <row_width> columns
		vector<string> wrap(const string& str, const int row_width) {
			vector<string> rows;
			string row;
			int space = row_width;
			for (string word : Tools::ssplit(str)) {
				int left = space - (row.empty() ? 0 : 1);
				if (left > 0 and fit(word, left) == word) {
					row += (row.empty() ? "" : " ") + word;
					space = left;
					continue;
				}
				if (not row.empty()) rows.push_back(row);
				//? Break words that are longer than a whole row
				while (true) {
					space = row_width;
					row = fit(word, space);
					if (row.empty() or row.size() == word.size()) break;
					rows.push_back(row);
					word.erase(0, row.size());
				}
			}
			if (not row.empty()) rows.push_back(row);
			return rows;
		}

		string format_time(const long long ms) {
			const long long s = ms / 1000;
			const auto two = [](const long long n) { return (n < 10 ? "0" : "") + std::to_string(n); };
			return s >= 3600
				? std::to_string(s / 3600) + ':' + two(s / 60 % 60) + ':' + two(s % 60)
				: std::to_string(s / 60) + ':' + two(s % 60);
		}

		string escape(const Color& c) {
			return Theme::dec_to_color(c.r, c.g, c.b, Config::getB("lowcolor"), "fg");
		}

		//* Progress bar fading from <from> to <to>
		string progress_bar(const int bar_width, const int percent, const Color& from, const Color& to) {
			string out;
			const int filled = bar_width * percent / 100;
			for (int i = 0; i < filled; ++i) {
				const auto mix = [&](const int a, const int b) { return a + (b - a) * i / bar_width; };
				out += escape({mix(from.r, to.r), mix(from.g, to.g), mix(from.b, to.b)}) + "■";
			}
			out += Theme::c("meter_bg");
			for (int i = filled; i < bar_width; ++i) out += "■";
			return out;
		}
	}

	int corner_width(const string& boxes) {
		if (boxes.find("spotify") == string::npos or boxes.find("cpu") == string::npos) return 0;
		const int corner = std::clamp(Term::width * 28 / 100, min_width, 60);
		const bool shared_width = boxes.find("proc") != string::npos and not Config::getB("cpu_wide");
		const int room = shared_width ? static_cast<int>(std::round(Term::width * Cpu::width_p / 100.0)) : (int)Term::width;
		return room - corner >= Cpu::min_width ? corner : 0;
	}

	string title(const string& number_color) {
		return number_color + (Config::getB("tty_mode") ? "5" : "⁵") + Theme::c("title") + "spotify";
	}

	string draw(const bool force_redraw) {
		if (Runner::stopping) return "";
		if (force_redraw) redraw = true;
		start_threads();

		static Draw::Meter meter;
		static int meter_width = -1;
		static string old_line_color;

		const auto state = read_state();
		const bool tty_mode = Config::getB("tty_mode");

		string notice;
		if (state.status == Status::starting) notice = "Looking for Spotify...";
		else if (state.status == Status::idle) notice = "Nothing playing";
		else if (state.status == Status::error) notice = "Windows does not report any media";

		//? Colors of the album cover, the theme is used when there are none
		const bool colored = notice.empty() and not tty_mode and state.colors;
		const Color first = colored ? state.colors->first : Color{}, second = colored ? state.colors->second : Color{};
		const string line_color = colored ? escape(first) : Theme::c("cpu_box");
		const string hi_color = colored ? escape(first) : Theme::c("hi_fg");
		const string artist_color = colored ? escape(second) : Theme::c("main_fg");

		string out;
		if (redraw or line_color != old_line_color) {
			//? The other boxes normally cover the rest of the screen
			if (redraw and Config::current_boxes.size() == 1) out += Term::clear;
			box = Draw::createBox(x, y, width, height, line_color, true, title(hi_color));
			out += box;
			old_line_color = line_color;
			meter_width = -1;
			redraw = false;
		}

		const int inner = width - 4;
		const string blank(std::max(0, inner), ' ');
		out += Fx::ub + Theme::c("main_fg");
		for (int row = 1; row < height - 1; ++row) out += Mv::to(y + row, x + 2) + blank;

		//? With enough height the album gets its own line and lyrics are shown below, without lyrics the text is centered
		const bool tall = height >= 7;
		const bool lyrics = height >= 8 and notice.empty() and state.lyrics and not state.lyrics->empty();
		const int top = y + 1 + (tall and not lyrics ? (height - 7) / 2 : 0);
		const int bar_y = top + (lyrics ? 3 : tall ? 4 : 2);
		out += Mv::to(top, x + 2);

		int space = inner;
		if (not notice.empty())
			return out + Theme::c("main_fg") + fit(notice, space) + Fx::reset;

		const string icon = tty_mode ? (state.playing ? "> " : "= ") : (state.playing ? "▶ " : "‖ ");
		space -= 2;
		out += hi_color + icon + Theme::c("title") + Fx::b + fit(state.song.title, space) + Fx::ub;

		space = inner;
		out += Mv::to(top + 1, x + 2) + artist_color + fit(state.song.artist, space);
		if (tall) {
			space = inner;
			out += Mv::to(top + 2, x + 2) + Theme::c("main_fg") + fit(state.song.album, space);
		}
		else if (not state.song.album.empty() and space >= 8) {
			if (not state.song.artist.empty()) {
				space -= 3;
				out += Theme::c("main_fg") + " - ";
			}
			out += Theme::c("main_fg") + fit(state.song.album, space);
		}

		const long long elapsed = elapsed_ms(state);
		if (state.song.duration > 0) {
			const string left = format_time(elapsed), right = format_time(state.song.duration);
			const int percent = static_cast<int>(elapsed * 100 / state.song.duration);
			const int new_width = inner - static_cast<int>(left.size() + right.size()) - 2;
			if (new_width != meter_width) {
				meter_width = new_width;
				meter = Draw::Meter{meter_width, "free"};
			}
			out += Mv::to(bar_y, x + 2) + Theme::c("main_fg") + left + ' '
				+ (colored ? progress_bar(meter_width, percent, first, second) : meter(percent))
				+ Theme::c("main_fg") + Mv::to(bar_y, x + 2 + inner - static_cast<int>(right.size())) + right;
		}

		if (lyrics) {
			//? The current line in color followed by the next ones, or only the next ones before the first line
			const auto& lines = *state.lyrics;
			int row_y = bar_y + 2;
			const int end_y = y + height - 1;
			size_t next = 0;
			while (next < lines.size() and lines[next].start <= elapsed) ++next;
			for (size_t i = next > 0 ? next - 1 : 0; i < lines.size() and row_y < end_y; ++i) {
				const bool current = i + 1 == next;
				auto rows = wrap(lines[i].text, inner);
				if (rows.empty()) {
					if (not current) continue;
					rows.push_back(tty_mode ? "..." : "♪");
				}
				out += current ? hi_color + Fx::b : Fx::ub + Theme::c("main_fg");
				for (const auto& row : rows) {
					if (row_y >= end_y) break;
					out += Mv::to(row_y++, x + 2) + row;
				}
				out += Fx::ub;
			}
		}

		return out + Fx::reset;
	}

	void check() {
		SetConsoleOutputCP(CP_UTF8);
		shown = true;
		start_threads();
		State state;
		//? Wait for the song, then for the lyrics lookup
		for (int i = 0; i < 300; ++i) {
			std::this_thread::sleep_for(100ms);
			state = read_state();
			if (state.status == Status::idle or state.status == Status::error or state.lyrics) break;
			if (state.status == Status::ok and (state.song.artist.empty() or state.song.duration == 0) and i > 20) break;
		}
		if (state.status != Status::ok) {
			std::cout << (state.status == Status::idle ? "Spotify is not playing anything on this computer."
				: "Windows did not report any media.") << std::endl;
			return;
		}
		const long long elapsed = elapsed_ms(state);
		const auto hex = [](const Color& c) {
			string out = "#";
			for (const int v : {c.r, c.g, c.b}) out += {"0123456789abcdef"[v / 16], "0123456789abcdef"[v % 16]};
			return out;
		};
		std::cout << "Title:    " << state.song.title << "\nArtist:   " << state.song.artist << "\nAlbum:    " << state.song.album
			<< "\nPosition: " << format_time(elapsed) << " / " << format_time(state.song.duration) << (state.playing ? "" : " (paused)")
			<< "\nColors:   " << (state.colors ? hex(state.colors->first) + ' ' + hex(state.colors->second) : string("none"))
			<< "\nLyrics:   " << (not state.lyrics ? "lookup failed" : state.lyrics->empty() ? "none found"
				: std::to_string(state.lyrics->size()) + " lines") << std::endl;
	}
}
