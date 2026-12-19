#include "MinimalLatestApp.h"
#include "AutomationOptions.h"

#if defined(DEMO_PLATFORM_IOS)
#include <SDL3/SDL_main.h>
#endif

#ifdef _WIN32
#include <windows.h>
#endif

#include <filesystem>
#include <stdexcept>
#include <string>

namespace
{
class SdlSession
{
public:
	SdlSession()
	{
		if(!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD))
		{
			throw std::runtime_error(std::string("SDL_Init failed: ") + SDL_GetError());
		}

#if defined(DEMO_PLATFORM_IOS)
		const char* basePath = SDL_GetBasePath();
		if(basePath == nullptr)
		{
			throw std::runtime_error(std::string("SDL_GetBasePath failed: ") + SDL_GetError());
		}

		std::error_code pathError;
		std::filesystem::current_path(std::filesystem::path(basePath) / "assets", pathError);
		if(pathError)
		{
			throw std::runtime_error("Could not select the iOS asset directory: " + pathError.message());
		}
#endif
	}

	~SdlSession()
	{
		SDL_Quit();
	}

	SdlSession(const SdlSession&) = delete;
	SdlSession& operator=(const SdlSession&) = delete;
};

}  // namespace

int main(int argc, char** argv)
{
	// getchar();
	// Get the logger instance
	utils::Logger& logger = utils::Logger::getInstance();
	// logger.enableFileOutput(false);  // Don't write log to file
	logger.setShowFlags(utils::Logger::eSHOW_TIME);
	logger.setLogLevel(utils::Logger::LogLevel::eINFO); // Default is Warning, we show more information
	LOGI("Starting ... ");

	try
	{
		bool showHelp = false;
		const auto automationOptions = demo::app::parseAutomationOptions(argc, argv, showHelp);
		if(showHelp)
		{
			demo::app::printUsage();
			return 0;
		}

		{
			SdlSession sdl;
			const demo::rhi::Extent2D initialWindowSize =
#if defined(DEMO_PLATFORM_IOS)
			    {1280, 720};
#else
			    {1920, 1080};
#endif
			MinimalLatestApp app(initialWindowSize, automationOptions);
			app.run();
			if(automationOptions.autoExit)
				std::cerr << "[MGIP_SHUTDOWN] begin" << std::endl;
		}
		// Static destructors run later. The harness must still wait for process exit.
		if(automationOptions.autoExit)
			std::cerr << "[MGIP_SHUTDOWN] app-released" << std::endl;
	}
	catch (const std::exception& e)
	{
		LOGE("%s", e.what());
		return 1;
	}
	return 0;
}
