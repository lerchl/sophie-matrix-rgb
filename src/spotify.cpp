#include "spotify.hpp"
#include "base64.hpp"
#include "error.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <format>
#include <httplib.h>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace chrono = std::chrono;

constexpr auto kSpotifyAccountsHost = "https://accounts.spotify.com";
constexpr auto kSpotifyApiHost = "https://api.spotify.com";
constexpr auto kRefreshBuffer = chrono::seconds(60);

static std::string log_ts() {
    return std::format("{0:%F_%T} - ", chrono::floor<chrono::seconds>(
                                           chrono::system_clock::now()));
}

void spotifyPollLoop(
    std::condition_variable &app_cv, std::mutex &app_mutex,
    const std::atomic<bool> &app_running, ConfigManager &config_manager,
    std::atomic<std::shared_ptr<std::optional<CurrentlyPlaying>>>
        &currently_playing) {

    while (app_running) {
        auto config = config_manager.get();

        const bool has_auth = config->spotify_authorization.has_value();
        const bool has_creds =
            config->spotify_api_credentials.has_value() &&
            config->spotify_api_credentials->id.has_value() &&
            config->spotify_api_credentials->secret.has_value();

        if (!has_auth || !has_creds) {
            std::cout
                << log_ts()
                << "Not authorized with a spotify account or spotify api "
                   "credentials not even set, trying again in 30 seconds..."
                << std::endl;
            std::unique_lock<std::mutex> lock(app_mutex);
            app_cv.wait_for(lock, chrono::seconds(30),
                            [&app_running] { return !app_running.load(); });
            continue;
        }

        SpotifyAuthorization auth = *config->spotify_authorization;
        SpotifyApiCredentials creds = *config->spotify_api_credentials;

        bool refresh_ok = true;
        if (auth.expires_at <= chrono::system_clock::now() + kRefreshBuffer) {
            httplib::Client accounts_client(kSpotifyAccountsHost);
            accounts_client.set_connection_timeout(10);
            accounts_client.set_read_timeout(10);

            const std::string credentials = *creds.id + ":" + *creds.secret;

            httplib::Headers headers = {
                {"Authorization", "Basic " + base64_encode(credentials)},
            };
            const std::string body =
                "grant_type=refresh_token&refresh_token=" + auth.refresh_token;

            auto res =
                accounts_client.Post("/api/token", headers, body,
                                     "application/x-www-form-urlencoded");

            if (!res || res->status != 200) {
                std::cerr << log_ts() << "Spotify token refresh failed"
                          << (res ? (", status " + std::to_string(res->status))
                                  : "")
                          << std::endl;
                refresh_ok = false;
            } else {
                try {
                    const auto tokens = json::parse(res->body);
                    auth.access_token =
                        tokens.at("access_token").get<std::string>();
                    // Spotify doesn't always rotate the refresh_token — keep
                    // the old one if it's not present in the response.
                    if (tokens.contains("refresh_token")) {
                        auth.refresh_token =
                            tokens.at("refresh_token").get<std::string>();
                    }
                    const int expires_in = tokens.at("expires_in").get<int>();
                    auth.expires_at = chrono::system_clock::now() +
                                      chrono::seconds(expires_in);
                    config_manager.patch(auth); // persist refreshed tokens
                } catch (const std::exception &e) {
                    std::cerr << log_ts()
                              << "Failed to parse Spotify refresh response: "
                              << e.what() << std::endl;
                    refresh_ok = false;
                }
            }
        }

        if (!refresh_ok) {
            // Likely a revoked/invalid refresh_token — back off rather than
            // retrying every 5s against a broken state.
            std::unique_lock<std::mutex> lock(app_mutex);
            app_cv.wait_for(lock, chrono::seconds(15),
                            [&app_running] { return !app_running.load(); });
            continue;
        }

        // --- Fetch currently-playing ---
        httplib::Client api_client(kSpotifyApiHost);
        api_client.set_connection_timeout(10);
        api_client.set_read_timeout(10);

        httplib::Headers headers = {
            {"Authorization", "Bearer " + auth.access_token}};
        auto res = api_client.Get("/v1/me/player/currently-playing", headers);

        if (!res) {
            std::cerr << log_ts()
                      << "Spotify currently-playing request failed: "
                      << httplib::to_string(res.error()) << std::endl;
            // Keep last published value; try again next cycle.
        } else if (res->status == 204) {
            std::cout << log_ts()
                      << "Spotify currently-playing nothing is playing"
                      << std::endl;

            currently_playing.store(
                std::make_shared<std::optional<CurrentlyPlaying>>(
                    CurrentlyPlaying{true, std::nullopt}));
        } else if (res->status == 401) {
            // Token rejected despite passing our expiry check — e.g. user
            // revoked access on Spotify's side. Let next cycle sort it out.
            std::cerr << log_ts()
                      << "Spotify currently-playing: unauthorized (401)"
                      << std::endl;
        } else if (res->status != 200) {
            std::cerr << log_ts() << "Spotify currently-playing failed, status "
                      << res->status << std::endl;
        } else {
            try {
                const auto body = json::parse(res->body);

                CurrentlyPlaying dto;
                dto.is_paused = !body.value("is_playing", false);
                dto.album_cover_url = std::nullopt;

                if (body.contains("item") && !body.at("item").is_null()) {
                    const auto &item = body.at("item");
                    const auto item_name = item.at("name").get<std::string>();
                    std::string artist_names;
                    for (const auto &a : item.at("artists")) {
                        if (!artist_names.empty())
                            artist_names += ", ";
                        artist_names += a.at("name").get<std::string>();
                    }

                    std::cout
                        << log_ts() << "Spotify currently-playing got item "
                        << item_name << " by " << artist_names << std::endl;

                    if (item.contains("album") &&
                        item.at("album").contains("images")) {
                        const auto &images = item.at("album").at("images");

                        const nlohmann::json *smallest = nullptr;
                        for (const auto &img : images) {
                            int width = img.at("width").get<int>();
                            if (width < 64) {
                                continue;
                            }
                            if (smallest == nullptr ||
                                width < smallest->at("width").get<int>()) {
                                smallest = &img;
                            }
                        }

                        if (smallest != nullptr) {
                            dto.album_cover_url =
                                smallest->at("url").get<std::string>();
                        }
                    }
                }

                currently_playing.store(
                    std::make_shared<std::optional<CurrentlyPlaying>>(dto));
            } catch (const std::exception &e) {
                std::cerr << log_ts()
                          << "Failed to parse Spotify currently-playing "
                             "response: "
                          << e.what() << std::endl;
            }
        }

        std::unique_lock<std::mutex> lock(app_mutex);
        app_cv.wait_for(lock, chrono::seconds(5),
                        [&app_running] { return !app_running.load(); });
    }
}
