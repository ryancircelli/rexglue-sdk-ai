// SPDX-License-Identifier: BSD-3-Clause
// NSURLSession transport for the Metal360 Live broker (HTTP and HTTPS, macOS and iOS).
#include "xam/live_broker.h"

#import <Foundation/Foundation.h>

#include <memory>

namespace rex::xam::live {

namespace {

struct Pending {
  std::optional<HttpResponse> response;
};

NSURLSession* SharedSession() {
  static NSURLSession* session = [] {
    NSURLSessionConfiguration* config = [NSURLSessionConfiguration ephemeralSessionConfiguration];
    config.requestCachePolicy = NSURLRequestReloadIgnoringLocalCacheData;
    config.HTTPShouldSetCookies = NO;
    return [NSURLSession sessionWithConfiguration:config];
  }();
  return session;
}

}  // namespace

std::optional<HttpResponse> AppleHttpRequest(std::string_view method, const std::string& url,
                                             const std::string& body, int timeout_ms) {
  @autoreleasepool {
    NSURL* target = [NSURL URLWithString:[NSString stringWithUTF8String:url.c_str()]];
    if (!target) {
      return std::nullopt;
    }
    NSMutableURLRequest* request =
        [NSMutableURLRequest requestWithURL:target
                                cachePolicy:NSURLRequestReloadIgnoringLocalCacheData
                            timeoutInterval:timeout_ms / 1000.0];
    request.HTTPMethod = [[NSString alloc] initWithBytes:method.data()
                                                  length:method.size()
                                                encoding:NSASCIIStringEncoding];
    [request setValue:@"application/json" forHTTPHeaderField:@"Accept"];
    if (!body.empty()) {
      request.HTTPBody = [NSData dataWithBytes:body.data() length:body.size()];
      [request setValue:@"application/json" forHTTPHeaderField:@"Content-Type"];
    }

    // The handler may run after a timeout returns, so it owns its result and signal.
    auto pending = std::make_shared<Pending>();
    dispatch_semaphore_t done = dispatch_semaphore_create(0);
    NSURLSessionDataTask* task = [SharedSession()
        dataTaskWithRequest:request
          completionHandler:^(NSData* data, NSURLResponse* response, NSError* error) {
            if (!error && [response isKindOfClass:[NSHTTPURLResponse class]]) {
              HttpResponse result;
              result.status = int(((NSHTTPURLResponse*)response).statusCode);
              if (data) {
                result.body.assign(static_cast<const char*>(data.bytes), data.length);
              }
              pending->response = std::move(result);
            }
            dispatch_semaphore_signal(done);
          }];
    [task resume];
    if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW,
                                                    int64_t(timeout_ms) * NSEC_PER_MSEC)) != 0) {
      [task cancel];
      return std::nullopt;
    }
    return pending->response;
  }
}

}  // namespace rex::xam::live
