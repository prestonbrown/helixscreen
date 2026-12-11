// Copyright (C) 2025-2026 356C LLC
// SPDX-License-Identifier: GPL-3.0-or-later

#include "system/platform_https.h"

#include <spdlog/spdlog.h>

#import <Foundation/Foundation.h>
#include <cstdint>

/// Collects one response, cancelling the task once its body, declared or
/// received, passes the cap.
@interface HelixHttpsCollector : NSObject <NSURLSessionDataDelegate>
- (instancetype)initWithMaxBytes:(size_t)maxBytes;
@property(nonatomic, readonly) NSMutableData* body;
@property(nonatomic, readonly) NSInteger status;
@property(nonatomic, readonly) BOOL tooLarge;
@property(nonatomic, readonly, nullable) NSError* error;
@property(nonatomic, readonly) dispatch_semaphore_t done;
@end

@implementation HelixHttpsCollector {
    size_t _maxBytes;
}

- (instancetype)initWithMaxBytes:(size_t)maxBytes {
    if ((self = [super init])) {
        _maxBytes = maxBytes;
        _body = [NSMutableData data];
        _done = dispatch_semaphore_create(0);
    }
    return self;
}

- (void)URLSession:(NSURLSession*)session
              dataTask:(NSURLSessionDataTask*)task
    didReceiveResponse:(NSURLResponse*)response
     completionHandler:(void (^)(NSURLSessionResponseDisposition))completionHandler {
    if ([response isKindOfClass:[NSHTTPURLResponse class]])
        _status = static_cast<NSHTTPURLResponse*>(response).statusCode;
    const long long declared = response.expectedContentLength;
    if (declared >= 0 && static_cast<unsigned long long>(declared) > _maxBytes) {
        _tooLarge = YES;
        completionHandler(NSURLSessionResponseCancel);
        return;
    }
    completionHandler(NSURLSessionResponseAllow);
}

- (void)URLSession:(NSURLSession*)session
          dataTask:(NSURLSessionDataTask*)task
    didReceiveData:(NSData*)data {
    if (_body.length + data.length > _maxBytes) {
        _tooLarge = YES;
        [task cancel];
        return;
    }
    [_body appendData:data];
}

- (void)URLSession:(NSURLSession*)session
                    task:(NSURLSessionTask*)task
    didCompleteWithError:(NSError*)error {
    if (!_tooLarge)
        _error = error;
    dispatch_semaphore_signal(_done);
}

@end

namespace helix::platform_https {

namespace {

struct Outcome {
    int status = 0; ///< 0: no answer arrived
    bool too_large = false;
    std::string body; ///< the response body, or the error text when status is 0
};

/// Run @p request to completion on the calling thread. @p timeout_sec bounds the
/// whole request: connect, TLS handshake, response and body.
Outcome perform(NSMutableURLRequest* request, int timeout_sec, size_t max_bytes) {
    @autoreleasepool {
        NSURLSessionConfiguration* config =
            [NSURLSessionConfiguration ephemeralSessionConfiguration];
        config.timeoutIntervalForRequest = timeout_sec;
        config.timeoutIntervalForResource = timeout_sec;
        config.waitsForConnectivity = NO;
        config.URLCache = nil;

        HelixHttpsCollector* collector = [[HelixHttpsCollector alloc] initWithMaxBytes:max_bytes];
        NSURLSession* session = [NSURLSession sessionWithConfiguration:config
                                                              delegate:collector
                                                         delegateQueue:nil];
        [[session dataTaskWithRequest:request] resume];
        // The resource timeout ends the task; the extra margin only guards a
        // completion that never arrives.
        const auto wait =
            dispatch_time(DISPATCH_TIME_NOW, static_cast<int64_t>(timeout_sec + 5) * NSEC_PER_SEC);
        const bool finished = dispatch_semaphore_wait(collector.done, wait) == 0;
        [session invalidateAndCancel];

        Outcome out;
        if (!finished) {
            out.body = "request did not complete";
            return out;
        }
        if (collector.tooLarge) {
            out.too_large = true;
            out.body = "response body over " + std::to_string(max_bytes) + " bytes";
            return out;
        }
        if (collector.error) {
            out.body = collector.error.localizedDescription.UTF8String ?: "request failed";
            return out;
        }
        out.status = static_cast<int>(collector.status);
        out.body.assign(static_cast<const char*>(collector.body.bytes), collector.body.length);
        return out;
    }
}

NSMutableURLRequest* make_request(const std::string& url, const std::string& user_agent) {
    NSURL* nsurl = [NSURL URLWithString:@(url.c_str())];
    if (!nsurl)
        return nil;
    NSMutableURLRequest* request = [NSMutableURLRequest requestWithURL:nsurl];
    [request setValue:@(user_agent.c_str()) forHTTPHeaderField:@"User-Agent"];
    return request;
}

} // namespace

std::pair<int, std::string> https_get(const std::string& url, const std::string& user_agent,
                                      const std::string& accept, int timeout_sec,
                                      size_t max_bytes) {
    NSMutableURLRequest* request = make_request(url, user_agent);
    if (!request)
        return {0, "invalid URL"};
    if (!accept.empty())
        [request setValue:@(accept.c_str()) forHTTPHeaderField:@"Accept"];
    Outcome out = perform(request, timeout_sec, max_bytes);
    if (out.too_large) {
        spdlog::warn("[https_ios] GET {}: {}", url, out.body);
        return {kBodyTooLarge, std::move(out.body)};
    }
    if (out.status == 0)
        spdlog::warn("[https_ios] GET {} failed: {}", url, out.body);
    return {out.status, std::move(out.body)};
}

std::pair<int, std::string>
https_post_binary(const std::string& url, const std::vector<unsigned char>& body,
                  const std::string& content_type, const std::string& content_encoding,
                  const std::string& user_agent, const std::string& api_key, int timeout_sec) {
    NSMutableURLRequest* request = make_request(url, user_agent);
    if (!request)
        return {0, "invalid URL"};
    request.HTTPMethod = @"POST";
    request.HTTPBody = [NSData dataWithBytes:body.data() length:body.size()];
    [request setValue:@(content_type.c_str()) forHTTPHeaderField:@"Content-Type"];
    if (!content_encoding.empty())
        [request setValue:@(content_encoding.c_str()) forHTTPHeaderField:@"Content-Encoding"];
    [request setValue:@(api_key.c_str()) forHTTPHeaderField:@"X-API-Key"];
    // A reply is a short acknowledgement; the cap only bounds a misbehaving server.
    constexpr size_t kMaxReplyBytes = 64 * 1024;
    Outcome out = perform(request, timeout_sec, kMaxReplyBytes);
    if (out.status == 0)
        spdlog::warn("[https_ios] POST {} failed: {}", url, out.body);
    return {out.status, std::move(out.body)};
}

bool https_get_bytes(const std::string& url, const std::string& user_agent, int timeout_sec,
                     size_t max_bytes, std::string& body) {
    NSMutableURLRequest* request = make_request(url, user_agent);
    if (!request)
        return false;
    Outcome out = perform(request, timeout_sec, max_bytes);
    if (out.status < 200 || out.status >= 300) {
        spdlog::debug("[https_ios] GET bytes {}: status {} {}", url, out.status,
                      out.status == 0 ? out.body : "");
        return false;
    }
    body = std::move(out.body);
    return true;
}

} // namespace helix::platform_https
