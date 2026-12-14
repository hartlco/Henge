// Shared by the menu bar Helper and the guest-only end-to-end image test.
#import <Foundation/Foundation.h>
#import "preview.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#ifndef HENGE_HELPER_VERSION
#define HENGE_HELPER_VERSION "1"
#endif
#define HOST "10.0.2.4"

// ---- talking to Henge ----

static int sendAll(int fd, const void *p, size_t n) {
    const char *c = p;
    while (n) {
        ssize_t w = send(fd, c, n, 0);
        if (w <= 0) return -1;
        c += w, n -= (size_t)w;
    }
    return 0;
}

// Some guests have no route to the private share from Helper's socket even
// though the system client can reach it. No shell, redirects or user curlrc.
// Only the small JSON job goes over stdin, never an image or a URL from a file.
static NSData *previewPost(NSData *body, int *status, BOOL recognize) {
    if (!body.length || body.length > HV_PREVIEW_BODY) return nil;
    NSTask *task = [NSTask new];
    task.executableURL = [NSURL fileURLWithPath:@"/usr/bin/curl"];
    task.arguments = @[@"-q", @"--silent", @"--noproxy", @"*", @"--connect-timeout", @"2",
                       @"--max-time", recognize ? @"60" : @"10", @"--max-filesize", @(HV_PREVIEW_REPLY).stringValue,
                       @"-H", @"X-Henge-Helper: " HENGE_HELPER_VERSION, @"-H", @"Content-Type: application/json",
                       @"--data-binary", @"@-", @"-w", @"%{http_code}", @"http://" HOST HV_PREVIEW_PATH];
    NSPipe *input = NSPipe.pipe, *output = NSPipe.pipe;
    [input.fileHandleForWriting writeData:body];
    [input.fileHandleForWriting closeFile];
    task.standardInput = input.fileHandleForReading;
    task.standardOutput = output;
    if (![task launchAndReturnError:NULL]) return nil;
    NSData *data = [output.fileHandleForReading readDataToEndOfFile];
    [task waitUntilExit];
    if (task.terminationStatus || data.length < 3 || data.length > HV_PREVIEW_REPLY + 3) return nil;
    NSUInteger end = data.length - 3;
    NSString *code = [[NSString alloc] initWithData:[data subdataWithRange:NSMakeRange(end, 3)] encoding:NSASCIIStringEncoding];
    *status = code.intValue;
    return [data subdataWithRange:NSMakeRange(0, end)];
}

// One request on its own connection. A plain socket: the server is Henge's own, and URLSession refuses plain HTTP.
static NSData *request(NSString *method, NSString *path, NSString *type, NSData *body, int *status, unsigned long *seq) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return nil;
    BOOL preview = [path isEqual:@HV_PREVIEW_PATH];
    id job = preview && body ? [NSJSONSerialization JSONObjectWithData:body options:0 error:NULL] : nil;
    BOOL recognize = [job isKindOfClass:NSDictionary.class] && [job[@"op"] isEqual:@"recognize"];
    struct timeval timeout = {.tv_sec = recognize ? 60 : preview ? 10 : 40};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout);
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof on);
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_port = htons(80)};
    inet_pton(AF_INET, HOST, &addr.sin_addr);
    if (connect(fd, (struct sockaddr *)&addr, sizeof addr) != 0) {
        close(fd);
        return preview ? previewPost(body, status, recognize) : nil;
    }
    NSString *head = [NSString stringWithFormat:@"%@ %@ HTTP/1.1\r\nHost: " HOST "\r\nX-Henge-Helper: " HENGE_HELPER_VERSION
                                                 "\r\n%@Content-Length: %lu\r\nConnection: close\r\n\r\n",
                                                method, path, type ? [NSString stringWithFormat:@"Content-Type: %@\r\n", type] : @"",
                                                (unsigned long)body.length];
    const char *text = head.UTF8String;
    if (sendAll(fd, text, strlen(text)) != 0 || (body.length && sendAll(fd, body.bytes, body.length) != 0)) {
        close(fd);
        return nil;
    }
    NSMutableData *all = [NSMutableData data];
    char piece[65536];
    for (;;) {
        ssize_t got = recv(fd, piece, sizeof piece, 0);
        if (got <= 0) break;
        if (preview && all.length + (NSUInteger)got > HV_PREVIEW_REPLY + 4096) {
            close(fd);
            return nil;
        }
        [all appendBytes:piece length:(NSUInteger)got];
    }
    close(fd);
    NSRange end = [all rangeOfData:[NSData dataWithBytes:"\r\n\r\n" length:4] options:0 range:NSMakeRange(0, all.length)];
    if (end.location == NSNotFound) return nil;
    NSString *headers = [[NSString alloc] initWithData:[all subdataWithRange:NSMakeRange(0, end.location)] encoding:NSUTF8StringEncoding];
    int code = 0;
    if (!headers || sscanf(headers.UTF8String, "HTTP/1.1 %d", &code) != 1) return nil;
    if (preview && all.length - NSMaxRange(end) > HV_PREVIEW_REPLY) return nil;
    if (status) *status = code;
    NSRange found = [headers rangeOfString:@"X-Henge-Seq: "];
    if (found.location != NSNotFound && seq) *seq = strtoul(headers.UTF8String + NSMaxRange(found), NULL, 10);
    NSUInteger start = NSMaxRange(end);
    return [all subdataWithRange:NSMakeRange(start, all.length - start)];
}
