#include "Platform.h"
#include "WindowApple.h"
#include "UtilLog.h"
#include "GfxDevice.h"
#include "UtilTimer.h"

#if defined(RUSH_PLATFORM_MAC) || defined(RUSH_PLATFORM_IOS)

#include <sys/sysctl.h>
#include <unistd.h>
#include <cmath>
#include <cstdlib>

using namespace Rush;

namespace Rush
{

extern Window*     g_mainWindow;
void closeWindowOnTerminationSignal();
extern GfxDevice*  g_mainGfxDevice;
extern GfxContext* g_mainGfxContext;

void        Platform_TerminateProcess(int status) { exit(status); }
GfxDevice*  Platform_GetGfxDevice() { return g_mainGfxDevice; }
GfxContext* Platform_GetGfxContext() { return g_mainGfxContext; }
Window*     Platform_GetWindow() { return g_mainWindow; }

void Platform_SetClipboardText(const char* text)
{
	NSString* str = [NSString stringWithUTF8String:text];
	if (!str)
	{
		return;
	}
#if defined(RUSH_PLATFORM_IOS)
	[UIPasteboard generalPasteboard].string = str;
#else
	NSPasteboard* pasteboard = [NSPasteboard generalPasteboard];
	[pasteboard clearContents];
	[pasteboard setString:str forType:NSPasteboardTypeString];
#endif
}

String Platform_GetClipboardText()
{
#if defined(RUSH_PLATFORM_IOS)
	NSString* str = [UIPasteboard generalPasteboard].string;
#else
	NSString* str = [[NSPasteboard generalPasteboard] stringForType:NSPasteboardTypeString];
#endif
	const char* utf8 = str ? [str UTF8String] : nullptr;
	return utf8 && utf8[0] ? String(utf8) : String();
}

bool Platform_IsDebuggerPresent()
{
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PID, getpid() };
	struct kinfo_proc info = {};
	size_t size = sizeof(info);
	sysctl(mib, 4, &info, &size, nullptr, 0);
	return (info.kp_proc.p_flag & P_TRACED) != 0;
}

// Filled once: function-local static initialization is thread-safe
const char* Platform_GetExecutableDirectory()
{
	struct Path
	{
		char text[4096] = {};
	};
	static const Path path = []
	{
		Path result;
		NSString* bundlePath = [[NSBundle mainBundle] bundlePath];
		strncpy(result.text, [bundlePath UTF8String], sizeof(result.text) - 1);
		return result;
	}();
	return path.text;
}

}

#if defined(RUSH_PLATFORM_MAC)

#import <Cocoa/Cocoa.h>

#include <atomic>

static constexpr short kActivityEventSubtype = 0x5257;
static std::atomic<bool> g_activityQueued = false;

@interface AppDelegate : NSObject<NSApplicationDelegate>
{
	bool terminated;
}

+ (AppDelegate *)sharedDelegate;
- (id)init;
- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender;
- (bool)applicationHasTerminated;

@end

@implementation AppDelegate

+ (AppDelegate *)sharedDelegate
{
	static id delegate = [AppDelegate new];
	return delegate;
}

- (id)init
{
	self = [super init];

	if (nil == self)
	{
		return nil;
	}

	self->terminated = false;
	return self;
}

- (NSApplicationTerminateReply)applicationShouldTerminate:(NSApplication *)sender
{
	RUSH_UNUSED(sender);
	if (g_mainWindow && g_mainWindow->getDesc().closeBehavior == WindowCloseBehavior::Broadcast)
	{
		RUSH_LOG("Close requested: Cmd+Q, Quit menu or system");
		g_mainWindow->requestClose();
		return NSTerminateCancel;
	}
	if (!self->terminated)
	{
		RUSH_LOG("Closing: quit requested (close button, Cmd+Q, Quit menu or system)");
	}
	self->terminated = true;
	return NSTerminateCancel;
}

- (bool)applicationHasTerminated
{
	return self->terminated;
}

@end

namespace Rush
{

Window* Platform_CreateWindow(const WindowDesc& desc) { return new WindowMac(desc); }

double takeActivityTimeout();
u64 takeNextFrameStart();

static void sleepUntilFrameStart()
{
	const u64 start = takeNextFrameStart();
	const u64 now   = Timer::nowNs();
	if (start <= now || start - now > 100'000'000)
	{
		return;
	}

	Timer::sleepNs(start - now);
}

static void waitForActivity(double timeoutSeconds)
{
	g_activityQueued = false;
	@autoreleasepool
	{
		[NSApp nextEventMatchingMask:NSEventMaskAny
						   untilDate:[NSDate dateWithTimeIntervalSinceNow:timeoutSeconds]
							  inMode:NSDefaultRunLoopMode
							 dequeue:NO];
	}
}

void Platform_NotifyActivity()
{
	if (!NSApp || g_activityQueued.exchange(true))
	{
		return;
	}
	@autoreleasepool
	{
		NSEvent* event = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
											location:NSZeroPoint
									   modifierFlags:0
										   timestamp:0
										windowNumber:0
											 context:nil
											 subtype:kActivityEventSubtype
											   data1:0
											   data2:0];
		[NSApp postEvent:event atStart:NO];
	}
}

static PlatformCallback_Update g_onUpdate     = nullptr;
static void*                   g_onUpdateData = nullptr;
static bool                    g_inFrame      = false;

static void runFrame()
{
	g_inFrame = true;
	if (g_mainWindow)
	{
		g_mainWindow->pollEvents();
	}

	Gfx_BeginFrame();
	if (g_onUpdate)
	{
		g_onUpdate(g_onUpdateData);
	}
	Gfx_EndFrame();
	Gfx_Present();
	g_inFrame = false;
}

// AppKit runs its own event loop while it tracks a resize, a window move or a menu, so frames render from inside it
void runModalFrame()
{
	if (g_inFrame || !g_onUpdate || Platform_IsExitRequested())
	{
		return;
	}

	@autoreleasepool
	{
		takeNextFrameStart();
		runFrame();
	}
}

void Platform_Run(PlatformCallback_Update onUpdate, void* userData)
{
	g_onUpdate     = onUpdate;
	g_onUpdateData = userData;

	@autoreleasepool
	{
		[NSApplication sharedApplication];

		id dg = [AppDelegate sharedDelegate];
		[NSApp setDelegate:dg];
		// Background apps may not be activated at all: macOS otherwise activates
		// an app launched by the active one (a terminal) on its first events,
		// whatever its policy. Their windows still show.
		const bool background = g_mainWindow && g_mainWindow->getDesc().background;
		[NSApp setActivationPolicy:background ? NSApplicationActivationPolicyProhibited : NSApplicationActivationPolicyRegular];
		if (!background)
		{
			[NSApp activateIgnoringOtherApps:YES];
		}
		[NSApp finishLaunching];

		[[NSNotificationCenter defaultCenter]
			postNotificationName:NSApplicationWillFinishLaunchingNotification
			object:NSApp];

		[[NSNotificationCenter defaultCenter]
			postNotificationName:NSApplicationDidFinishLaunchingNotification
			object:NSApp];

		id quitMenuItem = [[[NSMenuItem alloc]
			initWithTitle:@"Quit"
			action:@selector(terminate:)
			keyEquivalent:@"q"] autorelease];

		id appMenu = [[NSMenu new] autorelease];
		[appMenu addItem:quitMenuItem];

		id appMenuItem = [[NSMenuItem new] autorelease];
		[appMenuItem setSubmenu:appMenu];

		id menubar = [[NSMenu new] autorelease];
		[menubar addItem:appMenuItem];
		[NSApp setMainMenu:menubar];

		while (true)
		{
			@autoreleasepool
			{
				closeWindowOnTerminationSignal();
				if (Platform_IsExitRequested() || [dg applicationHasTerminated] || (g_mainWindow && g_mainWindow->isClosed()))
				{
					break;
				}

				sleepUntilFrameStart();

				while (NSEvent* event = [NSApp
						nextEventMatchingMask:NSEventMaskAny
						untilDate:[NSDate distantPast]
						inMode:NSDefaultRunLoopMode
						dequeue:YES])
				{
					if ([event type] == NSEventTypeApplicationDefined && [event subtype] == kActivityEventSubtype)
					{
						g_activityQueued = false;
						continue;
					}
					if (g_mainWindow)
					{
						WindowMac* window = static_cast<WindowMac*>(g_mainWindow);
						window->processEvent(event);
					}
					[NSApp sendEvent:event];
					[NSApp updateWindows];
				}

				runFrame();

				if (const double timeout = takeActivityTimeout(); timeout >= 0.0)
				{
					waitForActivity(timeout);
				}
			}
		}
	}
}

}

#endif // RUSH_PLATFORM_MAC

#if defined(RUSH_PLATFORM_IOS)

#import <UIKit/UIKit.h>

static AppConfig g_appConfig;
static WindowIOS* g_pendingWindow = nullptr;

namespace Rush
{

Window* Platform_CreateWindow(const WindowDesc& desc)
{
	if (g_pendingWindow)
	{
		WindowIOS* w = g_pendingWindow;
		g_pendingWindow = nullptr;
		return w;
	}
	return new WindowIOS(desc);
}

void Platform_Run(PlatformCallback_Update, void*)
{
	RUSH_ASSERT_MSG(false, "Platform_Run should not be called directly on iOS");
}

void Platform_NotifyActivity() {}

u64 takeNextFrameStart();

}

static CADisplayLink* g_displayLink = nil;
static dispatch_source_t g_frameStartTimer = nil;
static bool g_framePending = false;

static void runFrame()
{
	@autoreleasepool
	{
		Gfx_BeginFrame();
		if (g_appConfig.onUpdate)
		{
			g_appConfig.onUpdate(g_appConfig.userData);
		}
		Gfx_EndFrame();
		Gfx_Present();
	}
}

// The run loop keeps delivering touches while a frame waits for its start, so they reach that frame
static void runFrameAtStart()
{
	const u64 start = Rush::takeNextFrameStart();
	const u64 now   = Timer::nowNs();
	if (start <= now || start - now > 100'000'000)
	{
		runFrame();
		return;
	}

	if (!g_frameStartTimer)
	{
		g_frameStartTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, DISPATCH_TIMER_STRICT, dispatch_get_main_queue());
		dispatch_source_set_event_handler(g_frameStartTimer, ^{
			if (g_framePending)
			{
				g_framePending = false;
				runFrame();
			}
		});
		dispatch_resume(g_frameStartTimer);
	}

	g_framePending = true;
	dispatch_source_set_timer(g_frameStartTimer, dispatch_time(DISPATCH_TIME_NOW, s64(start - now)), DISPATCH_TIME_FOREVER, 0);
}

static void cancelPendingFrame()
{
	g_framePending = false;
	if (g_frameStartTimer)
	{
		dispatch_source_set_timer(g_frameStartTimer, DISPATCH_TIME_FOREVER, DISPATCH_TIME_FOREVER, 0);
	}
}
static RushViewController* g_viewController = nil; // outlives scenes: iOS may reconnect one

static void shutdownIOS()
{
	cancelPendingFrame();
	[g_displayLink invalidate];
	g_displayLink = nil;

	if (g_appConfig.onShutdown)
	{
		g_appConfig.onShutdown(g_appConfig.userData);
	}

	Platform_Shutdown();
}

@interface RushSceneDelegate : UIResponder <UIWindowSceneDelegate>
@property (strong, nonatomic) UIWindow* window;
@end

@implementation RushSceneDelegate

- (void)scene:(UIScene*)scene willConnectToSession:(UISceneSession*)session options:(UISceneConnectionOptions*)connectionOptions
{
	UIWindowScene* windowScene = (UIWindowScene*)scene;
	CGRect screenBounds = windowScene.coordinateSpace.bounds;

	self.window = [[UIWindow alloc] initWithWindowScene:windowScene];

	if (g_viewController)
	{
		self.window.rootViewController = g_viewController;
		[self.window makeKeyAndVisible];
		[g_viewController.view becomeFirstResponder];
		return;
	}

	RushViewController* vc = [[RushViewController alloc] initWithNibName:nil bundle:nil];
	RushMetalView* metalView = [[RushMetalView alloc] initWithFrame:screenBounds];
	metalView.contentScaleFactor = windowScene.screen.nativeScale;
	metalView.autoresizingMask = UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
	metalView.multipleTouchEnabled = YES;
	vc.view = metalView;
	g_viewController = vc;

	self.window.rootViewController = vc;
	[self.window makeKeyAndVisible];
	[metalView becomeFirstResponder];

	// Create the Rush window and set up its metal layer BEFORE Platform_Startup,
	// so the GfxDevice sees a valid CAMetalLayer during initialization.
	WindowDesc windowDesc;
	windowDesc.width = (int)screenBounds.size.width;
	windowDesc.height = (int)screenBounds.size.height;
	windowDesc.caption = g_appConfig.name;

	WindowIOS* rushWindow = new WindowIOS(windowDesc);
	rushWindow->setUIWindow(self.window);
	rushWindow->setViewController(vc);

	g_pendingWindow = rushWindow;

	Platform_Startup(g_appConfig);

	if (g_appConfig.onStartup)
	{
		g_appConfig.onStartup(g_appConfig.userData);
	}

	g_displayLink = [CADisplayLink displayLinkWithTarget:self selector:@selector(renderFrame:)];
	if (g_appConfig.vsync > 0)
	{
		g_displayLink.preferredFramesPerSecond = 60 / g_appConfig.vsync;
	}
	[g_displayLink addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSDefaultRunLoopMode];
}

// Metal rejects command buffers committed in the background
- (void)sceneDidEnterBackground:(UIScene*)scene
{
	if (!g_displayLink)
	{
		return;
	}
	g_displayLink.paused = YES;
	cancelPendingFrame();
	Gfx_QueryProgress(Gfx_GetPendingProgressId(), GfxProgressFlags::Wait);
	if (g_appConfig.onSuspend)
	{
		g_appConfig.onSuspend(g_appConfig.userData);
	}
}

- (void)sceneWillEnterForeground:(UIScene*)scene
{
	if (!g_displayLink || !g_displayLink.paused)
	{
		return;
	}
	if (g_appConfig.onResume)
	{
		g_appConfig.onResume(g_appConfig.userData);
	}
	g_displayLink.paused = NO;
}

- (void)renderFrame:(CADisplayLink*)displayLink
{
	@autoreleasepool
	{
		if (Platform_IsExitRequested() || (g_mainWindow && g_mainWindow->isClosed()))
		{
			shutdownIOS();
			Platform_TerminateProcessFatal(0);
			return;
		}

		if (g_framePending)
		{
			return;
		}

		if (g_mainWindow)
		{
			const CFTimeInterval interval = displayLink.targetTimestamp - displayLink.timestamp;
			static_cast<WindowIOS*>(g_mainWindow)->setFrameInterval(interval > 0.0 ? u64(llround(interval * 1e9)) : 0);
		}

		runFrameAtStart();
	}
}

@end

@interface RushAppDelegate : UIResponder <UIApplicationDelegate>
@end

@implementation RushAppDelegate

- (UISceneConfiguration*)application:(UIApplication*)application
	configurationForConnectingSceneSession:(UISceneSession*)connectingSceneSession
	options:(UISceneConnectionOptions*)options
{
	UISceneConfiguration* config = [[[UISceneConfiguration alloc] initWithName:nil sessionRole:connectingSceneSession.role] autorelease];
	config.delegateClass = [RushSceneDelegate class];
	return config;
}

- (void)applicationWillTerminate:(UIApplication*)application
{
	shutdownIOS();
}

@end

namespace Rush
{

int Platform_Main(const AppConfig& cfg)
{
	g_appConfig = cfg;

	@autoreleasepool
	{
		return UIApplicationMain(cfg.argc, cfg.argv, nil, NSStringFromClass([RushAppDelegate class]));
	}
}

}

#endif // RUSH_PLATFORM_IOS

#endif // RUSH_PLATFORM_MAC || RUSH_PLATFORM_IOS
