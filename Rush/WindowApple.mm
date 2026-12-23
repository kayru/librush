#include "WindowApple.h"
#include "MathCommon.h"
#include "UtilLog.h"

#if defined(RUSH_PLATFORM_MAC) || defined(RUSH_PLATFORM_IOS)

#import <QuartzCore/CADisplayLink.h>
#import <QuartzCore/CAMetalLayer.h>

using namespace Rush;

#if defined(RUSH_PLATFORM_MAC)

#include <CoreGraphics/CoreGraphics.h>
#include <IOKit/hidsystem/IOLLEvent.h> // NX_DEVICE*KEYMASK
#include <algorithm>
#include <cmath>
#include <iterator>

namespace Rush
{
void runModalFrame();
} // namespace Rush

@interface RushWindow: NSWindow
{
	@public WindowMac* parent;
	@public CADisplayLink* trackingLink;
}
- (void)trackingTick:(CADisplayLink*)link;
@end

@implementation RushWindow
- (void)trackingTick:(CADisplayLink*)link
{
	RUSH_UNUSED(link);
	parent->updateResolutionScale();
	Rush::runModalFrame();
}
@end

@interface WindowMacInternal : NSObject<NSWindowDelegate>
{
	uint32_t windowCount;
}

+ (WindowMacInternal*)sharedDelegate;
- (id)init;
- (void)windowCreated:(NSWindow*)window;
- (void)windowWillClose:(NSNotification*)notification;
- (BOOL)windowShouldClose:(NSWindow*)window;
- (void)windowDidResize:(NSNotification*)notification;
- (void)windowWillStartLiveResize:(NSNotification*)notification;
- (void)windowDidEndLiveResize:(NSNotification*)notification;
- (void)windowDidChangeBackingProperties:(NSNotification*)notification;
- (void)windowDidBecomeKey:(NSNotification *)notification;
- (void)windowDidResignKey:(NSNotification *)notification;
- (void)windowWillEnterFullScreen:(NSNotification*)notification;
- (void)windowDidEnterFullScreen:(NSNotification*)notification;
- (void)windowDidFailToEnterFullScreen:(NSWindow*)window;
- (void)windowWillExitFullScreen:(NSNotification*)notification;
- (void)windowDidExitFullScreen:(NSNotification*)notification;
- (void)windowDidFailToExitFullScreen:(NSWindow*)window;

@end

@implementation WindowMacInternal

+ (WindowMacInternal*)sharedDelegate
{
	static id windowDelegate = [WindowMacInternal new];
	return windowDelegate;
}

- (id)init
{
	self = [super init];
	if (nil == self)
	{
		return nil;
	}

	self->windowCount = 0;
	return self;
}

- (void)windowCreated:(NSWindow*)window
{
	RUSH_ASSERT(window);

	[window setDelegate:self];

	RUSH_ASSERT(self->windowCount < ~0u);
	self->windowCount += 1;
}

- (void)windowWillClose:(NSNotification*)notification
{
	RUSH_UNUSED(notification);
}

- (BOOL)windowShouldClose:(NSWindow*)window
{
	RUSH_ASSERT(window);

	Rush::Window* parent = ((RushWindow*)window)->parent;
	if (parent->getDesc().closeBehavior == Rush::WindowCloseBehavior::Broadcast)
	{
		RUSH_LOG("Close requested: close button");
		parent->requestClose();
		return NO;
	}

	[window setDelegate:nil];

	RUSH_ASSERT(self->windowCount);
	self->windowCount -= 1;

	if (self->windowCount == 0)
	{
		[NSApp terminate:self];
		return false;
	}

	return true;
}

- (void)windowDidResize:(NSNotification*)notification
{
	RushWindow* window = notification.object;
	if (![window inLiveResize])
	{
		return;
	}

	window->parent->updateResolutionScale();
	Rush::runModalFrame();
}

- (void)windowWillStartLiveResize:(NSNotification*)notification
{
	RushWindow* window = notification.object;
	window->parent->getMetalLayer().presentsWithTransaction = YES;
}

- (void)windowDidEndLiveResize:(NSNotification*)notification
{
	RushWindow* window = notification.object;
	window->parent->getMetalLayer().presentsWithTransaction = NO;
	window->parent->updateResolutionScale();
	// Live resize eats the mouse-up
	window->parent->releaseMouseButtons((u32)[NSEvent pressedMouseButtons]);
}

- (void)windowDidChangeBackingProperties:(NSNotification*)notification
{
	RushWindow* window = notification.object;
	window->parent->updateResolutionScale();
}

- (void)windowDidBecomeKey:(NSNotification*)notification
{
	RushWindow* window = notification.object;
	window->parent->setFocused(true);
}

- (void)windowDidResignKey:(NSNotification*)notification
{
	RushWindow* window = notification.object;
	window->parent->setFocused(false);
}

- (void)windowWillEnterFullScreen:(NSNotification*)notification
{
	RushWindow* window = notification.object;
	window->parent->beginNativeFullscreenTransition();
}

- (void)windowDidEnterFullScreen:(NSNotification*)notification
{
	RushWindow* window = notification.object;
	window->parent->endNativeFullscreenTransition(true);
}

- (void)windowDidFailToEnterFullScreen:(NSWindow*)window
{
	((RushWindow*)window)->parent->endNativeFullscreenTransition(false);
}

- (void)windowWillExitFullScreen:(NSNotification*)notification
{
	RushWindow* window = notification.object;
	window->parent->beginNativeFullscreenTransition();
}

- (void)windowDidExitFullScreen:(NSNotification*)notification
{
	RushWindow* window = notification.object;
	window->parent->endNativeFullscreenTransition(false);
}

- (void)windowDidFailToExitFullScreen:(NSWindow*)window
{
	((RushWindow*)window)->parent->endNativeFullscreenTransition(true);
}

@end

@interface RushView: NSView
@end

@implementation RushView
- (void)keyDown:(NSEvent *)event
{
	RUSH_UNUSED(event);
}
@end

namespace Rush
{

static Key translateKeyMac(const NSEvent* event)
{
	const u16 keyCode = [event keyCode];

	switch (keyCode)
	{
		case 82: return Key_KP0;
		case 83: return Key_KP1;
		case 84: return Key_KP2;
		case 85: return Key_KP3;
		case 86: return Key_KP4;
		case 87: return Key_KP5;
		case 88: return Key_KP6;
		case 89: return Key_KP7;
		case 91: return Key_KP8;
		case 92: return Key_KP9;
		case 65: return Key_KPDecimal;
		case 75: return Key_KPDivide;
		case 67: return Key_KPMultiply;
		case 78: return Key_KPSubtract;
		case 69: return Key_KPAdd;
		case 76: return Key_KPEnter;
		case 81: return Key_KPEqual;
		default: break;
	}

	NSString* ignoring = [event charactersIgnoringModifiers];
	const unichar plain = [ignoring length] ? [ignoring characterAtIndex:0] : 0;
	NSString* key = plain >= NSUpArrowFunctionKey || plain == 127 ? ignoring : [event charactersByApplyingModifiers:0];
	if ([key length] == 0)
	{
		return Key_Unknown;
	}

	unichar firstChar = [key characterAtIndex:0];
	switch(firstChar)
	{
		case ' ':				return Key_Space;
		case '\'':				return Key_Apostrophe;
		case ',':				return Key_Comma;
		case '-':				return Key_Minus;
		case '.':				return Key_Period;
		case '/':				return Key_Slash;
		case '0': 				return Key_0;
		case '1': 				return Key_1;
		case '2': 				return Key_2;
		case '3': 				return Key_3;
		case '4': 				return Key_4;
		case '5': 				return Key_5;
		case '6': 				return Key_6;
		case '7': 				return Key_7;
		case '8': 				return Key_8;
		case '9': 				return Key_9;
		case ';':				return Key_Semicolon;
		case '=':				return Key_Equal;
		case 'A':
		case 'a': 				return Key_A;
		case 'B':
		case 'b': 				return Key_B;
		case 'C':
		case 'c': 				return Key_C;
		case 'D':
		case 'd': 				return Key_D;
		case 'E':
		case 'e': 				return Key_E;
		case 'F':
		case 'f': 				return Key_F;
		case 'G':
		case 'g': 				return Key_G;
		case 'H':
		case 'h': 				return Key_H;
		case 'I':
		case 'i': 				return Key_I;
		case 'J':
		case 'j': 				return Key_J;
		case 'K':
		case 'k': 				return Key_K;
		case 'L':
		case 'l': 				return Key_L;
		case 'M':
		case 'm': 				return Key_M;
		case 'N':
		case 'n': 				return Key_N;
		case 'O':
		case 'o': 				return Key_O;
		case 'P':
		case 'p': 				return Key_P;
		case 'Q':
		case 'q': 				return Key_Q;
		case 'R':
		case 'r': 				return Key_R;
		case 'S':
		case 's': 				return Key_S;
		case 'T':
		case 't': 				return Key_T;
		case 'U':
		case 'u': 				return Key_U;
		case 'V':
		case 'v': 				return Key_V;
		case 'W':
		case 'w': 				return Key_W;
		case 'X':
		case 'x': 				return Key_X;
		case 'Y':
		case 'y': 				return Key_Y;
		case 'Z':
		case 'z': 				return Key_Z;
		case '[':				return Key_LeftBracket;
		case '\\':				return Key_Backslash;
		case ']':				return Key_RightBracket;
		case '\r':				return Key_Enter;
		case '\t':				return Key_Tab;
		case 27:				return Key_Escape;
		case 127:				return Key_Backspace;
		case NSDeleteFunctionKey:		return Key_Delete;
		case NSHomeFunctionKey:			return Key_Home;
		case NSEndFunctionKey:			return Key_End;
		case NSInsertFunctionKey:		return Key_Insert;
		case NSRightArrowFunctionKey: 	return Key_Right;
		case NSLeftArrowFunctionKey: 	return Key_Left;
		case NSDownArrowFunctionKey: 	return Key_Down;
		case NSUpArrowFunctionKey: 		return Key_Up;
		case NSF1FunctionKey: 			return Key_F1;
		case NSF2FunctionKey: 			return Key_F2;
		case NSF3FunctionKey: 			return Key_F3;
		case NSF4FunctionKey: 			return Key_F4;
		case NSF5FunctionKey: 			return Key_F5;
		case NSF6FunctionKey: 			return Key_F6;
		case NSF7FunctionKey: 			return Key_F7;
		case NSF8FunctionKey: 			return Key_F8;
		case NSF9FunctionKey: 			return Key_F9;
		case NSF10FunctionKey: 			return Key_F10;
		case NSF11FunctionKey: 			return Key_F11;
		case NSF12FunctionKey: 			return Key_F12;
		case NSF13FunctionKey: 			return Key_F13;
		case NSF14FunctionKey: 			return Key_F14;
		case NSF15FunctionKey: 			return Key_F15;
		case NSF16FunctionKey: 			return Key_F16;
		case NSF17FunctionKey: 			return Key_F17;
		case NSF18FunctionKey: 			return Key_F18;
		case NSF19FunctionKey: 			return Key_F19;
		case NSF20FunctionKey: 			return Key_F20;
		case NSF21FunctionKey: 			return Key_F21;
		case NSF22FunctionKey: 			return Key_F22;
		case NSF23FunctionKey: 			return Key_F23;
		case NSF24FunctionKey: 			return Key_F24;
		case NSPageUpFunctionKey: 		return Key_PageUp;
		case NSPageDownFunctionKey: 	return Key_PageDown;
		case NSPrintScreenFunctionKey: 	return Key_PrintScreen;
		case NSScrollLockFunctionKey: 	return Key_ScrollLock;
		case NSPauseFunctionKey: 		return Key_Pause;
		case '`':						return Key_Backquote;
		default:						return Key_Unknown;
	};
}

WindowMac::WindowMac(const WindowDesc& desc)
	: WindowApple(desc)
{
	u32 styleMask = NSWindowStyleMaskTitled
		| NSWindowStyleMaskClosable
		| NSWindowStyleMaskMiniaturizable;

	if (desc.resizable)
	{
		styleMask |= NSWindowStyleMaskResizable;
	}

	NSScreen* mainScreen = [NSScreen mainScreen];

	NSRect screenRect = [mainScreen frame];
	const float centerX = (screenRect.size.width  - (float)desc.width)*0.5f;
	const float centerY = (screenRect.size.height - (float)desc.height)*0.5f;
	NSRect rect = NSMakeRect(centerX, centerY, desc.width, desc.height);

	RushWindow* window = [[RushWindow alloc]
		initWithContentRect:rect
		styleMask:styleMask
		backing:NSBackingStoreBuffered
		defer:YES
	];
	m_nativeWindow = window;
	window->parent = this;

	[window.contentView setWantsLayer:YES];

	NSString* appName = (desc.caption && desc.caption[0])
		? [NSString stringWithUTF8String:desc.caption]
		: [[NSProcessInfo processInfo] processName];
	[window setTitle:appName];
	if (desc.background)
	{
		[window orderBack:window];
	}
	else
	{
		[window makeKeyAndOrderFront:window];
	}
	[window setAcceptsMouseMovedEvents:YES];
	[window setBackgroundColor:[NSColor blackColor]];
	[[WindowMacInternal sharedDelegate] windowCreated:window];

	RushView* view = [[RushView alloc] init];
	[view setWantsLayer:YES];
	[window setContentView:view];
	[window makeFirstResponder:view];
	[view release];

	m_metalLayer = [CAMetalLayer layer];
	m_metalLayer.needsDisplayOnBoundsChange = YES;
	m_metalLayer.autoresizingMask = kCALayerWidthSizable | kCALayerHeightSizable;
	m_metalLayer.contentsGravity = kCAGravityTopLeft;
	[window.contentView setLayer:m_metalLayer];
	updateResolutionScale();

	window->trackingLink = [[window.contentView displayLinkWithTarget:window selector:@selector(trackingTick:)] retain];
	[window->trackingLink addToRunLoop:[NSRunLoop mainRunLoop] forMode:NSEventTrackingRunLoopMode];

	if (desc.fullScreen)
	{
		setFullscreen(true);
	}
	else if (desc.maximized)
	{
		[window setFrame:[mainScreen visibleFrame] display:YES animate:NO];
		updateResolutionScale();
	}
}

WindowMac::~WindowMac()
{
	RushWindow* window = (RushWindow*)m_nativeWindow;
	[window->trackingLink invalidate];
	[window->trackingLink release];
	window->trackingLink = nil;
	[m_nativeWindow close];
}

void* WindowMac::nativeHandle()
{
	return m_nativeWindow;
}

void WindowMac::setCaption(const char* str)
{
	NSString* title = str ? [NSString stringWithUTF8String:str] : @"";
	[m_nativeWindow setTitle:title];
}

void WindowMac::setSize(const Tuple2i& size)
{
	[m_nativeWindow setContentSize:NSMakeSize(size.x, size.y)];
	updateResolutionScale();
}

void WindowMac::setPosition(const Tuple2i& position)
{
	const CGFloat screenHeight = [[NSScreen mainScreen] frame].size.height;
	const NSPoint point = NSMakePoint((CGFloat)position.x, screenHeight - (CGFloat)position.y);
	[m_nativeWindow setFrameTopLeftPoint:point];
	m_pos = position;
}

Box2 WindowMac::getSafeArea() const
{
	if (!m_nativeWindow)
	{
		return Box2(Vec2(0.0f), getSizeFloat());
	}

	if (@available(macOS 12.0, *))
	{
		NSRect safeRect = [m_nativeWindow contentLayoutRect];
		NSRect contentRect = [[m_nativeWindow contentView] bounds];
		float left   = (float)(safeRect.origin.x - contentRect.origin.x);
		float right  = (float)((contentRect.origin.x + contentRect.size.width) - (safeRect.origin.x + safeRect.size.width));
		// NSRect uses bottom-left origin; our convention is top-left
		float top    = (float)((contentRect.origin.y + contentRect.size.height) - (safeRect.origin.y + safeRect.size.height));
		float bottom = (float)(safeRect.origin.y - contentRect.origin.y);
		return Box2(Vec2(left, top), getSizeFloat() - Vec2(right, bottom));
	}

	return Box2(Vec2(0.0f), getSizeFloat());
}

float WindowMac::displayHeadroom() const
{
	NSScreen* screen = m_nativeWindow ? [m_nativeWindow screen] : nil;
	if (!screen)
	{
		screen = [NSScreen mainScreen];
	}
	return screen ? (float)[screen maximumExtendedDynamicRangeColorComponentValue] : 1.0f;
}

float WindowMac::displayHeadroomPotential() const
{
	NSScreen* screen = m_nativeWindow ? [m_nativeWindow screen] : nil;
	if (!screen)
	{
		screen = [NSScreen mainScreen];
	}
	return screen ? (float)[screen maximumPotentialExtendedDynamicRangeColorComponentValue] : 1.0f;
}

u64 WindowMac::refreshNs() const
{
	NSScreen* screen = m_nativeWindow ? [m_nativeWindow screen] : nil;
	if (!screen)
	{
		screen = [NSScreen mainScreen];
	}

	const NSTimeInterval interval = screen ? [screen minimumRefreshInterval] : 0.0;
	return interval > 0.0 ? u64(llround(interval * 1e9)) : 0;
}

void WindowMac::updateResolutionScale()
{
	if (!m_nativeWindow)
	{
		return;
	}

	CGFloat scale = [m_nativeWindow backingScaleFactor];
	if (scale <= 0.0f)
	{
		scale = 1.0f;
	}

	const float scaleFloat = (float)scale;
	const bool scaleChanged = (m_resolutionScale.x != scaleFloat) || (m_resolutionScale.y != scaleFloat);
	m_resolutionScale = Vec2(scaleFloat, scaleFloat);

	NSView* contentView = [m_nativeWindow contentView];
	if (!contentView)
	{
		return;
	}
	const NSRect bounds = [contentView bounds];
	const bool sizeChanged = processResize({(int)bounds.size.width, (int)bounds.size.height});
	if (m_metalLayer)
	{
		m_metalLayer.frame = bounds;
		m_metalLayer.contentsScale = scale;
		m_metalLayer.drawableSize = CGSizeMake((CGFloat)m_size.x * scale, (CGFloat)m_size.y * scale);
	}
	if (scaleChanged && !sizeChanged)
	{
		broadcast(WindowEvent::Resize(m_size.x, m_size.y));
	}
}

void WindowMac::applyMouseLock(bool state)
{
	CGAssociateMouseAndMouseCursorPosition(!state);
	if (m_mouseLockMode == MouseLock::Pinned)
	{
		return;
	}
	if (state)
	{
		[NSCursor hide];
	}
	else
	{
		[NSCursor unhide];
	}
}

bool WindowMac::setFullscreen(bool state)
{
	if (state == m_fullScreen)
	{
		return true;
	}

	if (m_nativeFullscreenTransition)
	{
		return false;
	}

	if ([m_nativeWindow styleMask] & NSWindowStyleMaskFullScreen)
	{
		// AppKit throws if NSWindowStyleMaskFullScreen is cleared outside its own transition
		[m_nativeWindow toggleFullScreen:nil];
		return true;
	}

	if (state)
	{
		// Save the frame rather than the content size so the restored window keeps its title bar height
		const NSRect frame = [m_nativeWindow frame];
		m_windowedFrameOrigin = Vec2((float)frame.origin.x, (float)frame.origin.y);
		m_windowedFrameSize = Vec2((float)frame.size.width, (float)frame.size.height);
		m_windowedStyleMask = (u32)[m_nativeWindow styleMask];
		m_windowedCollectionBehavior = (u64)[m_nativeWindow collectionBehavior];

		NSScreen* screen = [m_nativeWindow screen] ?: [NSScreen mainScreen];
		const NSRect screenFrame = [screen frame];

		[m_nativeWindow setCollectionBehavior:(m_nativeWindow.collectionBehavior
			& ~NSWindowCollectionBehaviorFullScreenPrimary) | NSWindowCollectionBehaviorFullScreenNone];
		[m_nativeWindow setStyleMask:NSWindowStyleMaskBorderless];
		[m_nativeWindow setFrame:screenFrame display:YES];
		[m_nativeWindow setLevel:NSMainMenuWindowLevel + 1];
	}
	else
	{
		[m_nativeWindow setStyleMask:(NSWindowStyleMask)m_windowedStyleMask];
		[m_nativeWindow setCollectionBehavior:(NSWindowCollectionBehavior)m_windowedCollectionBehavior];
		[m_nativeWindow setLevel:NSNormalWindowLevel];

		const NSRect restoreFrame = NSMakeRect(
			m_windowedFrameOrigin.x, m_windowedFrameOrigin.y,
			m_windowedFrameSize.x, m_windowedFrameSize.y);
		[m_nativeWindow setFrame:restoreFrame display:YES];
	}

	m_fullScreen = state;

	updateResolutionScale();

	return true;
}

void WindowMac::beginNativeFullscreenTransition()
{
	m_nativeFullscreenTransition = true;
}

void WindowMac::endNativeFullscreenTransition(bool fullScreen)
{
	m_nativeFullscreenTransition = false;
	m_fullScreen = fullScreen;
	updateResolutionScale();
}

bool WindowMac::isContentMouseDown(NSEvent* event) const
{
	if (m_mouseLocked)
	{
		return true;
	}
	if ([event window] != m_nativeWindow)
	{
		return false;
	}
	NSView* contentView = [m_nativeWindow contentView];
	const NSPoint pos = [contentView convertPoint:[event locationInWindow] fromView:nil];
	return NSPointInRect(pos, [contentView bounds]);
}

Vec2 WindowMac::contentMousePos(NSEvent* event) const
{
	if (m_mouseLocked || [event window] != m_nativeWindow || !m_nativeWindow)
	{
		return m_mouse.pos;
	}

	NSPoint location = [event locationInWindow];
	if (NSView* contentView = [m_nativeWindow contentView])
	{
		location = [contentView convertPoint:location fromView:nil];
	}
	const Tuple2i size = getSize();
	return Vec2(clamp((float)location.x, 0.0f, (float)size.x), clamp((float)size.y - (float)location.y, 0.0f, (float)size.y));
}

namespace
{
struct Modifier
{
	u16 keyCode;
	Key key;
	NSUInteger mask;
	NSUInteger family; // 0 for Caps Lock, which toggles instead of being held
};
constexpr Modifier g_modifiers[] = {
	{59, Key_LeftControl, NX_DEVICELCTLKEYMASK, NSEventModifierFlagControl},
	{62, Key_RightControl, NX_DEVICERCTLKEYMASK, NSEventModifierFlagControl},
	{56, Key_LeftShift, NX_DEVICELSHIFTKEYMASK, NSEventModifierFlagShift},
	{60, Key_RightShift, NX_DEVICERSHIFTKEYMASK, NSEventModifierFlagShift},
	{55, Key_LeftSuper, NX_DEVICELCMDKEYMASK, NSEventModifierFlagCommand},
	{54, Key_RightSuper, NX_DEVICERCMDKEYMASK, NSEventModifierFlagCommand},
	{58, Key_LeftAlt, NX_DEVICELALTKEYMASK, NSEventModifierFlagOption},
	{61, Key_RightAlt, NX_DEVICERALTKEYMASK, NSEventModifierFlagOption},
	{57, Key_CapsLock, NSEventModifierFlagCapsLock, 0},
};
} // namespace

void WindowMac::pollEvents()
{
	if (!m_osInputEnabled)
	{
		return;
	}
	const CGEventFlags flags = CGEventSourceFlagsState(kCGEventSourceStateCombinedSessionState);
	for (u16 code = 0; code < RUSH_COUNTOF(m_keyOfCode); ++code)
	{
		const Key key = m_keyOfCode[code];
		if (key == Key_Unknown)
		{
			continue;
		}
		// CGEventSourceKeyState misses modifiers remapped in System Settings, so check the modifier flags instead.
		const Modifier* const modifier = std::find_if(std::begin(g_modifiers), std::end(g_modifiers), [&](const Modifier& m) { return m.keyCode == code; });
		const bool held = modifier != std::end(g_modifiers) ? (NSUInteger(flags) & modifier->family) != 0 : CGEventSourceKeyState(kCGEventSourceStateCombinedSessionState, code);
		if (!held || !m_keyboard.keys[key])
		{
			m_keyOfCode[code] = Key_Unknown;
			if (m_keyboard.keys[key])
			{
				processInput(WindowEvent::KeyUp(key));
			}
		}
	}
}

bool WindowMac::processEvent(NSEvent* event)
{
	NSEventType eventType = [event type];
	if (!m_osInputEnabled)
	{
		switch (eventType)
		{
			case NSEventTypeLeftMouseDragged:
			case NSEventTypeRightMouseDragged:
			case NSEventTypeOtherMouseDragged:
			case NSEventTypeMouseMoved:
			case NSEventTypeLeftMouseDown:
			case NSEventTypeLeftMouseUp:
			case NSEventTypeRightMouseDown:
			case NSEventTypeRightMouseUp:
			case NSEventTypeOtherMouseDown:
			case NSEventTypeOtherMouseUp:
			case NSEventTypeScrollWheel:
			case NSEventTypeMagnify:
			case NSEventTypeKeyDown:
			case NSEventTypeKeyUp:
			case NSEventTypeFlagsChanged:
				return false;
			default:
				break;
		}
	}
	switch (eventType)
	{
		case NSEventTypeLeftMouseDragged:
		case NSEventTypeRightMouseDragged:
		case NSEventTypeOtherMouseDragged:
		case NSEventTypeMouseMoved:
		{
			if (!m_mouseLocked && [event window] != m_nativeWindow)
			{
				return false;
			}

			const Vec2 pos = m_mouseLocked ? m_mouse.pos + Vec2((float)[event deltaX], (float)[event deltaY]) : contentMousePos(event);
			processInput(WindowEvent::MouseMove(pos));
			if (m_mouseLocked && m_mouseLockMode == MouseLock::Pinned && m_nativeWindow)
			{
				const Vec2 pinned = pinnedCursorPos();
				NSView* contentView = [m_nativeWindow contentView];
				NSPoint inWindow = NSMakePoint((CGFloat)pinned.x, (CGFloat)getSize().y - (CGFloat)pinned.y);
				inWindow = contentView ? [contentView convertPoint:inWindow toView:nil] : inWindow;
				const NSPoint onScreen = [m_nativeWindow convertPointToScreen:inWindow];
				const CGFloat mainHeight = [[[NSScreen screens] firstObject] frame].size.height;
				CGWarpMouseCursorPosition(CGPointMake(onScreen.x, mainHeight - onScreen.y));
			}
			return true;
		}
		case NSEventTypeLeftMouseDown:
		case NSEventTypeRightMouseDown:
		case NSEventTypeOtherMouseDown:
		{
			const NSInteger button = [event buttonNumber];
			if (button < 0 || button >= (NSInteger)RUSH_COUNTOF(m_mouse.buttons) || !isContentMouseDown(event))
			{
				return false;
			}
			processInput(WindowEvent::MouseDown(contentMousePos(event), (u32)button));
			return true;
		}
		case NSEventTypeLeftMouseUp:
		case NSEventTypeRightMouseUp:
		case NSEventTypeOtherMouseUp:
		{
			const NSInteger button = [event buttonNumber];
			if (button >= 0)
			{
				processInput(WindowEvent::MouseUp(contentMousePos(event), (u32)button));
			}
			return true;
		}
		case NSEventTypeScrollWheel:
		{
			if ([event hasPreciseScrollingDeltas])
			{
				const Vec2 distance((float)[event scrollingDeltaX], (float)[event scrollingDeltaY]);
				processInput(WindowEvent::Scroll(distance.x / 40.0f, distance.y / 40.0f, distance));
			}
			else
			{
				processInput(WindowEvent::Scroll([event deltaX] * 0.25f, [event deltaY] * 0.25f));
			}
			return true;
		}
		case NSEventTypeMagnify:
		{
			const NSEventPhase phase = [event phase];
			const GesturePhase gesturePhase = (phase & NSEventPhaseBegan) ? GesturePhase::Begin
				: (phase & (NSEventPhaseEnded | NSEventPhaseCancelled)) ? GesturePhase::End
				: GesturePhase::Update;
			processInput(WindowEvent::Magnify((float)[event magnification], gesturePhase));
			return true;
		}
		case NSEventTypeKeyDown:
		{
			const Key key = translateKeyMac(event);
			const u16 code = [event keyCode];
			if (code < RUSH_COUNTOF(m_keyOfCode))
			{
				if (m_keyOfCode[code] != key)
				{
					processInput(WindowEvent::KeyUp(m_keyOfCode[code]));
				}
				m_keyOfCode[code] = key;
			}
			processInput(WindowEvent::KeyDown(key));

			if ([event modifierFlags] & NSEventModifierFlagCommand)
			{
				return true;
			}

			// One event can carry several characters (a dead key followed by one it does not combine with),
			// and characters outside the BMP come as surrogate pairs
			NSString* chars = [event characters];
			const NSUInteger length = [chars length];
			for (NSUInteger i = 0; i < length; ++i)
			{
				u32 cp = [chars characterAtIndex:i];
				if (cp >= 0xD800 && cp < 0xDC00 && i + 1 < length)
				{
					const u32 low = [chars characterAtIndex:i + 1];
					if (low >= 0xDC00 && low < 0xE000)
					{
						cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
						++i;
					}
				}
				// The function keys' private-use codes are keys, not text
				if (cp < 0xF700 || cp >= 0xF900)
				{
					processInput(WindowEvent::Char(cp));
				}
			}

			return true;
		}
		case NSEventTypeKeyUp:
		{
			Key key = translateKeyMac(event);
			const u16 code = [event keyCode];
			if (code < RUSH_COUNTOF(m_keyOfCode) && m_keyOfCode[code] != Key_Unknown)
			{
				key = m_keyOfCode[code];
				m_keyOfCode[code] = Key_Unknown;
			}
			processInput(WindowEvent::KeyUp(key));
			return true;
		}
		case NSEventTypeFlagsChanged:
		{
			const u16 keyCode = [event keyCode];
			const NSUInteger flags = [event modifierFlags];
			for (const Modifier& m : g_modifiers)
			{
				if (m.keyCode != keyCode)
				{
					continue;
				}
				const bool down = (flags & m.mask) != 0;
				if (m.family != 0 && keyCode < RUSH_COUNTOF(m_keyOfCode))
				{
					m_keyOfCode[keyCode] = down ? m.key : Key_Unknown;
				}
				if (down != m_keyboard.keys[m.key])
				{
					processInput(down ? WindowEvent::KeyDown(m.key) : WindowEvent::KeyUp(m.key));
				}
			}

			return true;
		}
		default:
			return false;
	}
}

} // namespace Rush

#endif // RUSH_PLATFORM_MAC

#if defined(RUSH_PLATFORM_IOS)

static Key translateKeyIOS(UIKeyboardHIDUsage usage)
{
	switch (usage)
	{
		case UIKeyboardHIDUsageKeyboardA: return Key_A;
		case UIKeyboardHIDUsageKeyboardB: return Key_B;
		case UIKeyboardHIDUsageKeyboardC: return Key_C;
		case UIKeyboardHIDUsageKeyboardD: return Key_D;
		case UIKeyboardHIDUsageKeyboardE: return Key_E;
		case UIKeyboardHIDUsageKeyboardF: return Key_F;
		case UIKeyboardHIDUsageKeyboardG: return Key_G;
		case UIKeyboardHIDUsageKeyboardH: return Key_H;
		case UIKeyboardHIDUsageKeyboardI: return Key_I;
		case UIKeyboardHIDUsageKeyboardJ: return Key_J;
		case UIKeyboardHIDUsageKeyboardK: return Key_K;
		case UIKeyboardHIDUsageKeyboardL: return Key_L;
		case UIKeyboardHIDUsageKeyboardM: return Key_M;
		case UIKeyboardHIDUsageKeyboardN: return Key_N;
		case UIKeyboardHIDUsageKeyboardO: return Key_O;
		case UIKeyboardHIDUsageKeyboardP: return Key_P;
		case UIKeyboardHIDUsageKeyboardQ: return Key_Q;
		case UIKeyboardHIDUsageKeyboardR: return Key_R;
		case UIKeyboardHIDUsageKeyboardS: return Key_S;
		case UIKeyboardHIDUsageKeyboardT: return Key_T;
		case UIKeyboardHIDUsageKeyboardU: return Key_U;
		case UIKeyboardHIDUsageKeyboardV: return Key_V;
		case UIKeyboardHIDUsageKeyboardW: return Key_W;
		case UIKeyboardHIDUsageKeyboardX: return Key_X;
		case UIKeyboardHIDUsageKeyboardY: return Key_Y;
		case UIKeyboardHIDUsageKeyboardZ: return Key_Z;
		case UIKeyboardHIDUsageKeyboard1: return Key_1;
		case UIKeyboardHIDUsageKeyboard2: return Key_2;
		case UIKeyboardHIDUsageKeyboard3: return Key_3;
		case UIKeyboardHIDUsageKeyboard4: return Key_4;
		case UIKeyboardHIDUsageKeyboard5: return Key_5;
		case UIKeyboardHIDUsageKeyboard6: return Key_6;
		case UIKeyboardHIDUsageKeyboard7: return Key_7;
		case UIKeyboardHIDUsageKeyboard8: return Key_8;
		case UIKeyboardHIDUsageKeyboard9: return Key_9;
		case UIKeyboardHIDUsageKeyboard0: return Key_0;
		case UIKeyboardHIDUsageKeyboardReturnOrEnter: return Key_Enter;
		case UIKeyboardHIDUsageKeyboardEscape: return Key_Escape;
		case UIKeyboardHIDUsageKeyboardDeleteOrBackspace: return Key_Backspace;
		case UIKeyboardHIDUsageKeyboardTab: return Key_Tab;
		case UIKeyboardHIDUsageKeyboardSpacebar: return Key_Space;
		case UIKeyboardHIDUsageKeyboardHyphen: return Key_Minus;
		case UIKeyboardHIDUsageKeyboardEqualSign: return Key_Equal;
		case UIKeyboardHIDUsageKeyboardOpenBracket: return Key_LeftBracket;
		case UIKeyboardHIDUsageKeyboardCloseBracket: return Key_RightBracket;
		case UIKeyboardHIDUsageKeyboardBackslash: return Key_Backslash;
		case UIKeyboardHIDUsageKeyboardSemicolon: return Key_Semicolon;
		case UIKeyboardHIDUsageKeyboardQuote: return Key_Apostrophe;
		case UIKeyboardHIDUsageKeyboardGraveAccentAndTilde: return Key_Backquote;
		case UIKeyboardHIDUsageKeyboardComma: return Key_Comma;
		case UIKeyboardHIDUsageKeyboardPeriod: return Key_Period;
		case UIKeyboardHIDUsageKeyboardSlash: return Key_Slash;
		case UIKeyboardHIDUsageKeyboardCapsLock: return Key_CapsLock;
		case UIKeyboardHIDUsageKeyboardF1: return Key_F1;
		case UIKeyboardHIDUsageKeyboardF2: return Key_F2;
		case UIKeyboardHIDUsageKeyboardF3: return Key_F3;
		case UIKeyboardHIDUsageKeyboardF4: return Key_F4;
		case UIKeyboardHIDUsageKeyboardF5: return Key_F5;
		case UIKeyboardHIDUsageKeyboardF6: return Key_F6;
		case UIKeyboardHIDUsageKeyboardF7: return Key_F7;
		case UIKeyboardHIDUsageKeyboardF8: return Key_F8;
		case UIKeyboardHIDUsageKeyboardF9: return Key_F9;
		case UIKeyboardHIDUsageKeyboardF10: return Key_F10;
		case UIKeyboardHIDUsageKeyboardF11: return Key_F11;
		case UIKeyboardHIDUsageKeyboardF12: return Key_F12;
		case UIKeyboardHIDUsageKeyboardPrintScreen: return Key_PrintScreen;
		case UIKeyboardHIDUsageKeyboardScrollLock: return Key_ScrollLock;
		case UIKeyboardHIDUsageKeyboardPause: return Key_Pause;
		case UIKeyboardHIDUsageKeyboardInsert: return Key_Insert;
		case UIKeyboardHIDUsageKeyboardHome: return Key_Home;
		case UIKeyboardHIDUsageKeyboardPageUp: return Key_PageUp;
		case UIKeyboardHIDUsageKeyboardDeleteForward: return Key_Delete;
		case UIKeyboardHIDUsageKeyboardEnd: return Key_End;
		case UIKeyboardHIDUsageKeyboardPageDown: return Key_PageDown;
		case UIKeyboardHIDUsageKeyboardRightArrow: return Key_Right;
		case UIKeyboardHIDUsageKeyboardLeftArrow: return Key_Left;
		case UIKeyboardHIDUsageKeyboardDownArrow: return Key_Down;
		case UIKeyboardHIDUsageKeyboardUpArrow: return Key_Up;
		case UIKeyboardHIDUsageKeyboardLeftControl: return Key_LeftControl;
		case UIKeyboardHIDUsageKeyboardLeftShift: return Key_LeftShift;
		case UIKeyboardHIDUsageKeyboardLeftAlt: return Key_LeftAlt;
		case UIKeyboardHIDUsageKeyboardLeftGUI: return Key_LeftSuper;
		case UIKeyboardHIDUsageKeyboardRightControl: return Key_RightControl;
		case UIKeyboardHIDUsageKeyboardRightShift: return Key_RightShift;
		case UIKeyboardHIDUsageKeyboardRightAlt: return Key_RightAlt;
		case UIKeyboardHIDUsageKeyboardRightGUI: return Key_RightSuper;
		default: return Key_Unknown;
	}
}

@implementation RushMetalView

+ (Class)layerClass
{
	return [CAMetalLayer class];
}

- (BOOL)canBecomeFirstResponder
{
	return YES;
}

- (void)touchesBegan:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event
{
	WindowIOS* w = static_cast<WindowIOS*>(parent);
	if (!w) { return; }

	for (UITouch* touch in touches)
	{
		CGPoint loc = [touch locationInView:self];
		w->touchBegan((__bridge void*)touch, Vec2((float)loc.x, (float)loc.y));
	}
}

- (void)touchesMoved:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event
{
	WindowIOS* w = static_cast<WindowIOS*>(parent);
	if (!w) { return; }

	for (UITouch* touch in touches)
	{
		CGPoint loc = [touch locationInView:self];
		w->touchMoved((__bridge void*)touch, Vec2((float)loc.x, (float)loc.y));
	}
}

- (void)touchesEnded:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event
{
	WindowIOS* w = static_cast<WindowIOS*>(parent);
	if (!w) { return; }

	for (UITouch* touch in touches)
	{
		CGPoint loc = [touch locationInView:self];
		w->touchEnded((__bridge void*)touch, Vec2((float)loc.x, (float)loc.y));
	}
}

- (void)touchesCancelled:(NSSet<UITouch*>*)touches withEvent:(UIEvent*)event
{
	[self touchesEnded:touches withEvent:event];
}

- (void)pressesBegan:(NSSet<UIPress*>*)presses withEvent:(UIPressesEvent*)event
{
	WindowIOS* w = static_cast<WindowIOS*>(parent);
	if (!w) { [super pressesBegan:presses withEvent:event]; return; }

	bool handled = false;
	for (UIPress* press in presses)
	{
		if (press.key)
		{
			const Key key = translateKeyIOS((UIKeyboardHIDUsage)press.key.keyCode);
			if (key != Key_Unknown && w->isOsInputEnabled())
			{
				w->processInput(WindowEvent::KeyDown(key));
				handled = true;
			}
		}
	}

	if (!handled) { [super pressesBegan:presses withEvent:event]; }
}

- (void)pressesEnded:(NSSet<UIPress*>*)presses withEvent:(UIPressesEvent*)event
{
	WindowIOS* w = static_cast<WindowIOS*>(parent);
	if (!w) { [super pressesEnded:presses withEvent:event]; return; }

	bool handled = false;
	for (UIPress* press in presses)
	{
		if (press.key)
		{
			const Key key = translateKeyIOS((UIKeyboardHIDUsage)press.key.keyCode);
			if (key != Key_Unknown && w->isOsInputEnabled())
			{
				w->processInput(WindowEvent::KeyUp(key));
				handled = true;
			}
		}
	}

	if (!handled) { [super pressesEnded:presses withEvent:event]; }
}

- (void)pressesCancelled:(NSSet<UIPress*>*)presses withEvent:(UIPressesEvent*)event
{
	[self pressesEnded:presses withEvent:event];
}

@end

@implementation RushViewController

- (BOOL)prefersStatusBarHidden { return YES; }
- (UIRectEdge)preferredScreenEdgesDeferringSystemGestures { return UIRectEdgeAll; }
- (BOOL)shouldAutorotate { return YES; }
- (UIInterfaceOrientationMask)supportedInterfaceOrientations { return UIInterfaceOrientationMaskLandscape; }

- (void)viewDidLayoutSubviews
{
	[super viewDidLayoutSubviews];
	if (parent)
	{
		static_cast<WindowIOS*>(parent)->updateResolutionScale();
	}
}

@end

namespace Rush
{

WindowIOS::WindowIOS(const WindowDesc& desc)
	: WindowApple(desc)
{
	m_fullScreen = true;
}

WindowIOS::~WindowIOS()
{
}

void* WindowIOS::nativeHandle()
{
	return m_uiWindow;
}

void WindowIOS::setViewController(RushViewController* vc)
{
	m_viewController = vc;
	vc->parent = this;

	RushMetalView* metalView = (RushMetalView*)vc.view;
	metalView->parent = this;

	m_metalLayer = (CAMetalLayer*)metalView.layer;
	m_metalLayer.framebufferOnly = NO;

	updateResolutionScale();
}

Box2 WindowIOS::getSafeArea() const
{
	if (!m_viewController)
	{
		return Box2(Vec2(0.0f), getSizeFloat());
	}

	UIEdgeInsets insets = m_viewController.view.safeAreaInsets;
	return Box2(
		Vec2((float)insets.left, (float)insets.top),
		getSizeFloat() - Vec2((float)insets.right, (float)insets.bottom));
}

int WindowIOS::findTouchByNativeId(void* nativeId) const
{
	for (size_t i = 0; i < m_nativeTouches.size(); ++i)
	{
		if (m_nativeTouches[i].nativeId == nativeId)
		{
			return (int)i;
		}
	}
	return -1;
}

void WindowIOS::touchBegan(void* nativeId, const Vec2& pos)
{
	// A touch never begun is ignored when it moves or ends
	if (!m_osInputEnabled)
	{
		return;
	}
	const u64 id = m_nextTouchId++;
	m_nativeTouches.push_back({nativeId, id});
	processTouchEvent(WindowEvent::Touch(WindowEventType_TouchBegin, id, pos));
}

void WindowIOS::touchMoved(void* nativeId, const Vec2& pos)
{
	const int idx = findTouchByNativeId(nativeId);
	if (idx < 0)
	{
		return;
	}
	processTouchEvent(WindowEvent::Touch(WindowEventType_TouchMove, m_nativeTouches[idx].id, pos));
}

void WindowIOS::touchEnded(void* nativeId, const Vec2& pos)
{
	const int idx = findTouchByNativeId(nativeId);
	if (idx < 0)
	{
		return;
	}
	const u64 id = m_nativeTouches[idx].id;
	m_nativeTouches[idx] = m_nativeTouches.back();
	m_nativeTouches.pop_back();
	processTouchEvent(WindowEvent::Touch(WindowEventType_TouchEnd, id, pos));
}

float WindowIOS::displayHeadroom() const
{
	UIScreen* screen = m_viewController ? m_viewController.view.window.screen : nil;
	if (!screen)
	{
		screen = [UIScreen mainScreen];
	}
	return screen ? (float)screen.currentEDRHeadroom : 1.0f;
}

float WindowIOS::displayHeadroomPotential() const
{
	UIScreen* screen = m_viewController ? m_viewController.view.window.screen : nil;
	if (!screen)
	{
		screen = [UIScreen mainScreen];
	}
	return screen ? (float)screen.potentialEDRHeadroom : 1.0f;
}

void WindowIOS::updateResolutionScale()
{
	if (!m_metalLayer || !m_viewController)
	{
		return;
	}

	UIView* view = m_viewController.view;
	const CGFloat scale = view.contentScaleFactor;

	const CGRect bounds = view.bounds;
	const Tuple2i pendingSize{(int)bounds.size.width, (int)bounds.size.height};
	const float scaleFloat = (float)scale;

	m_resolutionScale = Vec2(scaleFloat, scaleFloat);
	m_metalLayer.contentsScale = scale;

	if (pendingSize.x > 0 && pendingSize.y > 0)
	{
		m_metalLayer.drawableSize = CGSizeMake(
			(CGFloat)pendingSize.x * scale,
			(CGFloat)pendingSize.y * scale);

		processResize(pendingSize);
	}
}

} // namespace Rush

#endif // RUSH_PLATFORM_IOS

#endif // RUSH_PLATFORM_MAC || RUSH_PLATFORM_IOS
