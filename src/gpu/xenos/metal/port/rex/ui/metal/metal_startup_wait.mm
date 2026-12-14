#import <TargetConditionals.h>
#if TARGET_OS_IPHONE
#import <CoreFoundation/CoreFoundation.h>
#import <UIKit/UIKit.h>
#else
#import <AppKit/AppKit.h>
#endif
#import <QuartzCore/QuartzCore.h>
#include <SDL3/SDL_events.h>
#include <chrono>
#include <thread>

#include "rex/ui/metal/metal_startup_wait.h"

namespace rex::gpu::v10::metal {
#if TARGET_OS_IPHONE
namespace {
UIWindow* ActiveIOSWindow() {
  UIApplication* app = [UIApplication sharedApplication];
  if (!app) {
    return nil;
  }
  UIWindow* fallback = nil;
  for (UIScene* scene in app.connectedScenes) {
    if (![scene isKindOfClass:[UIWindowScene class]]) {
      continue;
    }
    UIWindowScene* window_scene = (UIWindowScene*)scene;
    for (UIWindow* candidate in window_scene.windows) {
      if (candidate.isKeyWindow && !candidate.hidden) {
        return candidate;
      }
      if (!fallback && !candidate.hidden && candidate.bounds.size.width > 0) {
        fallback = candidate;
      }
    }
  }
  return fallback;
}
}  // namespace

MetalStartupWaitResult WaitForMetalStartup(const std::function<bool()>& complete) {
  MetalStartupWaitResult result;
  if (![NSThread isMainThread]) {
    // Embedded iOS host: SwiftUI owns the main thread and UIWindow. Never touch UIKit or pump
    // SDL events off the main thread; just yield until startup completes.
    while (!complete()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(8));
      ++result.iterations;
    }
    return result;
  }
  @autoreleasepool {
    UIWindow* window = ActiveIOSWindow();
    constexpr NSTimeInterval kOverlayGraceSeconds = 0.5;
    NSDate* overlay_deadline =
        [NSDate dateWithTimeIntervalSinceNow:kOverlayGraceSeconds];
    UIView* overlay = nil;
    auto show_overlay = [&] {
      UIView* host_view = window.rootViewController ? window.rootViewController.view : window;
      if (!host_view) {
        return;
      }
      overlay = [[UIView alloc] initWithFrame:host_view.bounds];
      overlay.autoresizingMask =
          UIViewAutoresizingFlexibleWidth | UIViewAutoresizingFlexibleHeight;
      overlay.backgroundColor = [UIColor colorWithRed:0.075 green:0.085 blue:0.095 alpha:1.0];
      overlay.accessibilityLabel = @"Loading...";

      UILabel* title = [[[UILabel alloc] init] autorelease];
      title.text = @"Loading...";
      title.font = [UIFont systemFontOfSize:25 weight:UIFontWeightMedium];
      title.textColor = [UIColor whiteColor];
      title.textAlignment = NSTextAlignmentCenter;
      title.translatesAutoresizingMaskIntoConstraints = NO;
      [overlay addSubview:title];

      UILabel* detail = [[[UILabel alloc] init] autorelease];
      detail.text = @"Getting ready…";
      detail.font = [UIFont systemFontOfSize:14];
      detail.textColor = [UIColor colorWithWhite:0.7 alpha:1.0];
      detail.textAlignment = NSTextAlignmentCenter;
      detail.translatesAutoresizingMaskIntoConstraints = NO;
      [overlay addSubview:detail];

      UIActivityIndicatorView* spinner = [[[UIActivityIndicatorView alloc]
          initWithActivityIndicatorStyle:UIActivityIndicatorViewStyleLarge] autorelease];
      spinner.color = [UIColor whiteColor];
      spinner.translatesAutoresizingMaskIntoConstraints = NO;
      [overlay addSubview:spinner];

      [NSLayoutConstraint activateConstraints:@[
        [title.centerXAnchor constraintEqualToAnchor:overlay.centerXAnchor],
        [title.centerYAnchor constraintEqualToAnchor:overlay.centerYAnchor constant:-22],
        [detail.centerXAnchor constraintEqualToAnchor:overlay.centerXAnchor],
        [detail.topAnchor constraintEqualToAnchor:title.bottomAnchor constant:10],
        [spinner.centerXAnchor constraintEqualToAnchor:overlay.centerXAnchor],
        [spinner.topAnchor constraintEqualToAnchor:detail.bottomAnchor constant:22]
      ]];
      [host_view addSubview:overlay];
      [spinner startAnimating];
      [overlay layoutIfNeeded];
      result.overlay_shown = true;
    };

    while (!complete()) {
      @autoreleasepool {
        if (window && !overlay && overlay_deadline.timeIntervalSinceNow <= 0) {
          show_overlay();
        }
        const CFRunLoopRunResult run_result =
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.008, true);
        if (run_result == kCFRunLoopRunHandledSource) {
          ++result.events;
        }
        SDL_PumpEvents();
        ++result.iterations;
      }
    }
    [overlay removeFromSuperview];
    [overlay release];
  }
  return result;
}

void HideAppForBackgroundWork() {
  // iOS apps cannot hide windows or switch Dock activation policy.
}
#else
MetalStartupWaitResult WaitForMetalStartup(const std::function<bool()>& complete) {
  MetalStartupWaitResult result;
  if (![NSThread isMainThread]) {
    // Embedded iOS host: SwiftUI owns the main thread and UIWindow. Never touch UIKit or pump
    // SDL events off the main thread; just yield until startup completes.
    while (!complete()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(8));
      ++result.iterations;
    }
    return result;
  }
  @autoreleasepool {
    NSWindow* window = NSApp.mainWindow ?: NSApp.keyWindow;
    if (!window) {
      for (NSWindow* candidate in NSApp.windows) {
        if (candidate.visible && candidate.contentView.bounds.size.width > 200) {
          window = candidate;
          break;
        }
      }
    }
    // Warm starts finish in well under the grace period; showing the overlay
    // then only flashes it for a frame, so wait before creating it.
    constexpr NSTimeInterval kOverlayGraceSeconds = 0.5;
    NSDate* overlay_deadline =
        [NSDate dateWithTimeIntervalSinceNow:kOverlayGraceSeconds];
    NSView* overlay = nil;
    auto show_overlay = [&] {
      overlay = [[NSView alloc] initWithFrame:window.contentView.bounds];
      overlay.autoresizingMask = NSViewWidthSizable | NSViewHeightSizable;
      overlay.wantsLayer = YES;
      overlay.layer.backgroundColor =
          [NSColor colorWithCalibratedRed:0.075 green:0.085 blue:0.095 alpha:1].CGColor;
      NSString* loading_text = @"Loading...";
      [overlay setAccessibilityLabel:loading_text];

      NSTextField* title = [NSTextField labelWithString:loading_text];
      title.font = [NSFont systemFontOfSize:25 weight:NSFontWeightMedium];
      title.textColor = NSColor.whiteColor;
      title.alignment = NSTextAlignmentCenter;
      title.translatesAutoresizingMaskIntoConstraints = NO;
      [overlay addSubview:title];
      NSTextField* detail = [NSTextField labelWithString:@"Getting ready…"];
      detail.font = [NSFont systemFontOfSize:14];
      detail.textColor = [NSColor colorWithCalibratedWhite:0.7 alpha:1];
      detail.translatesAutoresizingMaskIntoConstraints = NO;
      [overlay addSubview:detail];
      NSProgressIndicator* spinner = [[[NSProgressIndicator alloc] init] autorelease];
      spinner.style = NSProgressIndicatorStyleSpinning;
      spinner.controlSize = NSControlSizeRegular;
      spinner.translatesAutoresizingMaskIntoConstraints = NO;
      [overlay addSubview:spinner];
      [NSLayoutConstraint activateConstraints:@[
        [title.centerXAnchor constraintEqualToAnchor:overlay.centerXAnchor],
        [title.centerYAnchor constraintEqualToAnchor:overlay.centerYAnchor constant:-22],
        [detail.centerXAnchor constraintEqualToAnchor:overlay.centerXAnchor],
        [detail.topAnchor constraintEqualToAnchor:title.bottomAnchor constant:10],
        [spinner.centerXAnchor constraintEqualToAnchor:overlay.centerXAnchor],
        [spinner.topAnchor constraintEqualToAnchor:detail.bottomAnchor constant:22]
      ]];
      [window.contentView addSubview:overlay positioned:NSWindowAbove relativeTo:nil];
      [spinner startAnimation:nil];
      [overlay layoutSubtreeIfNeeded];
      [window displayIfNeeded];
      result.overlay_shown = true;
    };

    while (!complete()) {
      @autoreleasepool {
        if (window && !overlay && overlay_deadline.timeIntervalSinceNow <= 0) {
          show_overlay();
        }
        // Cocoa animation/input stays alive; SDL retains queued window/input
        // events for its regular loop once startup finishes. Quit requests go
        // through the SDK's existing synchronous event watcher.
        NSEvent* event = [NSApp nextEventMatchingMask:NSEventMaskAny
            untilDate:[NSDate dateWithTimeIntervalSinceNow:0.008]
            inMode:NSDefaultRunLoopMode dequeue:YES];
        if (event) {
          [NSApp sendEvent:event];
          ++result.events;
        }
        SDL_PumpEvents();
        [NSApp updateWindows];
        ++result.iterations;
      }
    }
    [overlay removeFromSuperview];
    [overlay release];
    [window displayIfNeeded];
  }
  return result;
}

void HideAppForBackgroundWork() {
  @autoreleasepool {
    for (NSWindow* window in NSApp.windows) {
      [window orderOut:nil];
    }
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
  }
}
#endif
}  // namespace rex::gpu::v10::metal
