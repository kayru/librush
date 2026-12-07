#pragma once

#if defined(RUSH_PLATFORM_MAC) || defined(RUSH_PLATFORM_IOS)

#include "Window.h"

#ifdef __OBJC__

#if defined(RUSH_PLATFORM_IOS)
#import <UIKit/UIKit.h>
#else
#import <Cocoa/Cocoa.h>
#endif // RUSH_PLATFORM_IOS

@class CAMetalLayer;

#if defined(RUSH_PLATFORM_IOS)

@interface RushMetalView : UIView
{
	@public Rush::Window* parent;
}
@end

@interface RushViewController : UIViewController
{
	@public Rush::Window* parent;
}
@end

#endif // RUSH_PLATFORM_IOS

#else // __OBJC__

typedef void CAMetalLayer;

#if defined(RUSH_PLATFORM_MAC)
typedef void NSWindow;
typedef void NSEvent;
#else
typedef void UIWindow;
typedef void RushViewController;
typedef void RushMetalView;
#endif // RUSH_PLATFORM_MAC

#endif // __OBJC__

namespace Rush
{

class WindowApple : public Window
{
public:
	WindowApple(const WindowDesc& desc) : Window(desc) {}

	CAMetalLayer* getMetalLayer() const { return m_metalLayer; }

	virtual float displayHeadroom() const = 0;
	virtual float displayHeadroomPotential() const = 0;
	virtual u64 refreshNs() const = 0;

protected:
	CAMetalLayer* m_metalLayer = nullptr;
};

#if defined(RUSH_PLATFORM_MAC)

class WindowMac : public WindowApple
{
public:
	WindowMac(const WindowDesc& desc);
	virtual ~WindowMac();

	virtual void*          nativeHandle() override;
	virtual void           setCaption(const char* str) override;
	virtual void           setSize(const Tuple2i& size) override;
	virtual void           setPosition(const Tuple2i& position) override;
	virtual bool           setFullscreen(bool state) override;
	virtual Box2 getSafeArea() const override;

	virtual float displayHeadroom() const override;
	virtual float displayHeadroomPotential() const override;
	virtual u64 refreshNs() const override;

	virtual void pollEvents() override;

	bool processEvent(NSEvent* event);
	void updateResolutionScale();

	void beginNativeFullscreenTransition();
	void endNativeFullscreenTransition(bool fullScreen);

private:
	void applyMouseLock(bool state) override;
	bool isContentMouseDown(NSEvent* event) const;
	Vec2 contentMousePos(NSEvent* event) const;

	NSWindow* m_nativeWindow = nullptr;
	Vec2 m_windowedFrameOrigin = Vec2(0.0f);
	Vec2 m_windowedFrameSize = Vec2(0.0f);
	u32 m_windowedStyleMask = 0;
	u64 m_windowedCollectionBehavior = 0;
	bool m_nativeFullscreenTransition = false;
	Key m_keyOfCode[128] = {};
};

#elif defined(RUSH_PLATFORM_IOS)

class WindowIOS : public WindowApple
{
public:
	WindowIOS(const WindowDesc& desc);
	~WindowIOS();

	virtual void*          nativeHandle() override;
	virtual void           setCaption(const char*) override {}
	virtual void           setSize(const Tuple2i&) override {}
	virtual void           setPosition(const Tuple2i&) override {}
	virtual bool           setFullscreen(bool) override { return true; }
	virtual Box2 getSafeArea() const override;

	virtual float displayHeadroom() const override;
	virtual float displayHeadroomPotential() const override;
	virtual u64 refreshNs() const override { return m_frameIntervalNs; }
	void setFrameInterval(u64 intervalNs) { m_frameIntervalNs = intervalNs; }

	void setUIWindow(UIWindow* window) { m_uiWindow = window; }
	void setViewController(RushViewController* vc);
	void updateResolutionScale();

	using Window::processInput;

	void touchBegan(void* nativeId, const Vec2& pos);
	void touchMoved(void* nativeId, const Vec2& pos);
	void touchEnded(void* nativeId, const Vec2& pos);

private:
	int findTouchByNativeId(void* nativeId) const;

	struct NativeTouch
	{
		void* nativeId = nullptr;
		u64   id       = 0;
	};
	DynamicArray<NativeTouch> m_nativeTouches;
	u64                       m_nextTouchId = 1;

	UIWindow* m_uiWindow = nullptr;
	RushViewController* m_viewController = nullptr;
	u64 m_frameIntervalNs = 0;
};

#endif // RUSH_PLATFORM_MAC

}

#endif // RUSH_PLATFORM_MAC || RUSH_PLATFORM_IOS
