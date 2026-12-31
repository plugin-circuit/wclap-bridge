// PageView on macOS: WKWebView. Needs macOS 11 (content worlds); downloads need 11.3.
//
// A plugin's code can be loaded many times in one process, in different versions, and Objective-C has one namespace for
// all of it: our classes are made at run time, each copy of this code with names of its own.
//
// Private API, each used only if WebKit has it:
// - -[WKWebView _setDrawsBackground:]: no white behind the page
// - WKUIDelegatePrivate's _webViewDidRequestPointerLock:completionHandler: WebKit refuses pointer lock without it
// - -[WKWebView _evaluateJavaScript:withSourceURL:inFrame:inContentWorld:withUserGesture:completionHandler:]: see
// wake()
#include "page-core.h"

#import <Cocoa/Cocoa.h>
#import <WebKit/WebKit.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <sys/stat.h>

#if !__has_feature(objc_arc)
#error "needs -fobjc-arc"
#endif

namespace wclap_bridge {

namespace {

NSString *const kScheme = @"wclap";
NSString *const kHandler = @"wclap";

NSString *string(std::string_view text) {
	NSString *s = [[NSString alloc] initWithBytes:text.data() length:text.size() encoding:NSUTF8StringEncoding];
	if (!s) s = [[NSString alloc] initWithBytes:text.data() length:text.size() encoding:NSISOLatin1StringEncoding];
	return s ? s : @"";
}
// A page's text can have half a character (a lone surrogate). For that UTF8String is null, and dataUsingEncoding gives
// nil also if it may lose some, so it is replaced here.
std::string string(NSString *text) {
	if (!text) return {};
	if (NSData *data = [text dataUsingEncoding:NSUTF8StringEncoding])
		return {static_cast<const char *>(data.bytes), data.length};
	std::u16string units(text.length, 0);
	[text getCharacters:reinterpret_cast<unichar *>(units.data()) range:NSMakeRange(0, units.size())];
	const auto is = [&](size_t i, char16_t kind) { return i < units.size() && (units[i] & 0xfc00) == kind; };
	for (size_t i = 0; i < units.size(); ++i) {
		if (is(i, 0xd800) && is(i + 1, 0xdc00)) ++i;
		else if (is(i, 0xd800) || is(i, 0xdc00)) units[i] = 0xfffd;
	}
	NSString *whole = [NSString stringWithCharacters:reinterpret_cast<const unichar *>(units.data())
	                                          length:units.size()];
	NSData *data = [whole dataUsingEncoding:NSUTF8StringEncoding];
	return data ? std::string{static_cast<const char *>(data.bytes), data.length} : std::string{};
}
// As the file system has it, which needn't be valid UTF-8
NSURL *fileUrl(const std::filesystem::path &file) {
	return [NSURL fileURLWithFileSystemRepresentation:file.c_str() isDirectory:NO relativeToURL:nil];
}

class API_AVAILABLE(macos(11.0)) MacPageView;

// From our views and delegates to their owner; null once that is gone
const char kOwner = 0;
API_AVAILABLE(macos(11.0)) MacPageView *ownerOf(id object) {
	return static_cast<MacPageView *>([objc_getAssociatedObject(object, &kOwner) pointerValue]);
}
void setOwner(id object, void *owner) {
	objc_setAssociatedObject(
	    object, &kOwner, owner ? [NSValue valueWithPointer:owner] : nil, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
}

class ClassMaker {
public:
	ClassMaker(Class parent, const char *name) {
		// the address of something in this copy of the code; the counter for one unloaded from the same place before
		for (int i = 0; !made; ++i) {
			char unique[128];
			std::snprintf(unique, sizeof(unique), "%s_%p_%d", name, static_cast<const void *>(&kOwner), i);
			made = objc_allocateClassPair(parent, unique, 0);
		}
	}
	// `block` gets the object, then the method's arguments
	void method(SEL name, const char *types, id block) {
		class_addMethod(made, name, imp_implementationWithBlock(block), types);
	}
	void method(Protocol *protocol, SEL name, id block) {
		auto found = protocol_getMethodDescription(protocol, name, NO, YES);
		if (!found.name) found = protocol_getMethodDescription(protocol, name, YES, YES);
		if (found.name) method(name, found.types, block); // else this system doesn't call it
	}
	void override(SEL name, id block) {
		method(name, method_getTypeEncoding(class_getInstanceMethod(class_getSuperclass(made), name)), block);
	}
	Class finish() {
		objc_registerClassPair(made);
		return made;
	}

private:
	Class made = Nil;
};

using Reply = void (^)(id, NSString *);

class API_AVAILABLE(macos(11.0)) MacPageView final : public PageView {
public:
	explicit MacPageView(PageOptions options)
	    : core(std::make_shared<PageCore>(std::move(options), string(kScheme), "")), dialogs(core->options.dialogs) {
		delegate = [[delegateClass() alloc] init];
		setOwner(delegate, this);

		auto *configuration = [[WKWebViewConfiguration alloc] init];
		[configuration setURLSchemeHandler:delegate forURLScheme:kScheme];
		configuration.preferences.javaScriptCanOpenWindowsAutomatically = NO; // only on a click

		// Our script and its way to us live in a world of their own: the page sees neither
		auto *scripts = configuration.userContentController;
		[scripts addScriptMessageHandlerWithReply:delegate contentWorld:world name:kHandler];
		// Messages to the page are the replies to "n": evaluateJavaScript would count as a click each time
		const auto script = PageCore::script(R"js({
		post: (text) => window.webkit.messageHandlers.wclap.postMessage(text),
		listen: async (receive) => {
			for (let messages; (messages = await window.webkit.messageHandlers.wclap.postMessage('n'));) receive(messages)
		},
	})js");
		[scripts addUserScript:[[WKUserScript alloc] initWithSource:string(script)
		                                              injectionTime:WKUserScriptInjectionTimeAtDocumentStart
		                                           forMainFrameOnly:YES
		                                             inContentWorld:world]];

		view = [[viewClass() alloc] initWithFrame:NSMakeRect(0, 0, 400, 300) configuration:configuration];
		setOwner(view, this);
		view.navigationDelegate = delegate;
		view.UIDelegate = delegate;
		const SEL background = NSSelectorFromString(@"_setDrawsBackground:");
		if ([view respondsToSelector:background])
			reinterpret_cast<void (*)(id, SEL, BOOL)>(objc_msgSend)(view, background, NO);
		requests.savingCancelled = [this](int click) {
			checkLater(); // there may be some to tell of
			return downloads.drop(click);
		};
		load();
	}

	~MacPageView() override {
		core->closed = true;
		setOwner(view, nullptr);
		setOwner(delegate, nullptr);
		answerPoll(nil);
		requests.cancelAll([this](const std::string &name, int more, bool cancelled) {
			notice(*core, string(core->notAskedToSave(name, more, cancelled)));
		});
		view.navigationDelegate = nil;
		view.UIDelegate = nil;
		[view stopLoading];
		[view.configuration.userContentController removeAllScriptMessageHandlers];
		[view.configuration.userContentController removeAllUserScripts];
		[view removeFromSuperview];
	}

	bool attach(void *parent) override {
		if (!parent) return false;
		[(__bridge NSView *)parent addSubview:view];
		return true;
	}
	void detach() override { [view removeFromSuperview]; }
	void setSize(uint32_t width, uint32_t height) override { [view setFrameSize:NSMakeSize(width, height)]; }
	void setVisible(bool visible) override { view.hidden = !visible; }
	void *engine() const override { return (__bridge void *)view; }

	bool send(const void *data, size_t size) override {
		if (!core->queue(data, size)) return false;
		if (poll) flush();
		return true;
	}

private:
	const std::shared_ptr<PageCore> core;
	const PageDialogs &dialogs;
	WKWebView *view = nil;
	WKContentWorld *world = [WKContentWorld worldWithName:kHandler];
	NSObject<WKNavigationDelegate, WKUIDelegate, WKURLSchemeHandler, WKScriptMessageHandlerWithReply> *delegate = nil;
	Reply poll = nil; // the page waits for messages
	NSTimeInterval lastCrash = 0;

	void load() { [view loadRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:string(core->startUrl)]]]; }

	void answerPoll(NSArray *messages) {
		if (Reply reply = std::exchange(poll, nil)) reply(messages, nil);
	}
	void flush() {
		auto *messages = [NSMutableArray array];
		for (const auto &text : core->takeQueue()) [messages addObject:string(text)];
		answerPoll(messages);
		wake();
	}
	// A page that has nothing else to do looks at the reply only at its next event, which can take seconds. Any script
	// is one, but the public functions count as a click, and a page may do more after a click (open the browser).
	void wake() {
		const SEL run = NSSelectorFromString(
		    @"_evaluateJavaScript:withSourceURL:inFrame:inContentWorld:withUserGesture:completionHandler:");
		if (![view respondsToSelector:run]) return;
		reinterpret_cast<void (*)(id, SEL, NSString *, NSURL *, WKFrameInfo *, WKContentWorld *, BOOL, id)>(
		    objc_msgSend)(view, run, @"0", nil, nil, world, NO, nil);
	}

	void scriptMessage(WKScriptMessage *message, Reply reply) {
		if (!message.frameInfo.mainFrame || ![message.body isKindOfClass:[NSString class]]) return reply(nil, nil);
		NSString *body = message.body;
		if ([body isEqualToString:@"n"]) {
			answerPoll(nil); // the document before
			core->arrived();
			poll = [reply copy];
			if (core->hasQueue()) flush();
			return;
		}
		reply(nil, nil);
		const auto keep = core; // the plugin may close us in there
		keep->receiveFromScript(string(body));
	}

	void serve(id<WKURLSchemeTask> task) {
		const auto keep = core;
		NSURLRequest *request = task.request;
		auto response =
		    keep->respond(string(request.URL.absoluteString), string([request valueForHTTPHeaderField:@"Range"]));
		if (keep->closed) return; // the plugin closed us in there, which ended the task
		auto *headers = [NSMutableDictionary dictionary];
		for (const auto &[name, value] : response.headers) headers[string(name)] = string(value);
		[task didReceiveResponse:[[NSHTTPURLResponse alloc] initWithURL:request.URL
		                                                     statusCode:response.status
		                                                    HTTPVersion:@"HTTP/1.1"
		                                                   headerFields:headers]];
		[task didReceiveData:[NSData dataWithBytes:response.body.data() length:response.body.size()]];
		[task didFinish];
	}

	void openLink(NSURL *url) {
		const auto text = string(url.absoluteString);
		if (!PageCore::isExternal(text) || !requests.allows(Ask::link)) return;
		if (const auto open = dialogs.openLink) open(text); // a copy: it may close us
		else [[NSWorkspace sharedWorkspace] openURL:url];
	}

	// Only the page itself may ask the user, not frames in it, which can come from elsewhere. WebKit says which frame
	// it is (WKNavigationAction.sourceFrame, WKFrameInfo.mainFrame), but calls a page's own click() a click: whether
	// the user was there, `requests` knows from the events our view got.
	WKNavigationActionPolicy decide(WKNavigationAction *action) {
		if (@available(macOS 11.3, *))
			if (action.shouldPerformDownload) {
				if (action.sourceFrame.mainFrame) return download(action.request.URL);
				// WebKit may not know the frame, whatever its header says: then the user hears of it
				if (!action.sourceFrame) refuse(core->takeDownloadName(string(action.request.URL.absoluteString)));
				return WKNavigationActionPolicyCancel;
			}
		if (!action.targetFrame) return WKNavigationActionPolicyAllow; // a new window: see newWindow()
		if (!action.targetFrame.mainFrame) return WKNavigationActionPolicyAllow;
		if (core->isOwnPage(string(action.request.URL.absoluteString))) return WKNavigationActionPolicyAllow;
		if (action.navigationType == WKNavigationTypeLinkActivated && action.sourceFrame.mainFrame)
			openLink(action.request.URL);
		return WKNavigationActionPolicyCancel;
	}
	void newWindow(WKNavigationAction *action) {
		if (action.sourceFrame.mainFrame) openLink(action.request.URL);
	}

	API_AVAILABLE(macos(11.3)) WKNavigationActionPolicy download(NSURL *url) {
		const auto text = string(url.absoluteString);
		const bool isServed = core->isServed(text);
		if (!isServed && !PageDownloads::isOurs(text) && requests.savesLeft(downloads.count()))
			return WKNavigationActionPolicyDownload;
		const auto wanted = requests.claim(core->takeDownloadName(text), downloads.count());
		if (!wanted.click) {
			refuse(wanted.name);
			return WKNavigationActionPolicyCancel;
		}
		if (!isServed) {
			downloads.clicked(text, wanted);
			checkLater();
			return WKNavigationActionPolicyDownload;
		}
		// WebKit's downloads know nothing of our scheme
		const auto page = core;
		saveFile(wanted, ^(NSURL *target) {
			if (!target) return;
			// The plugin may close us in there: the user has chosen a place, and gets the file or a message even so
			const auto response = page->respond(text, "");
			NSError *error = nil;
			auto *asked = target;
			const auto failed = [&] {
				if (page->closed) notice(*page, whyNotSaved(asked, error));
				else notSaved(asked, error);
			};
			if (response.status != 200) return failed();
			target = behind(target, &error);
			auto *file = target ? placeFor(target, &error) : nil;
			auto *data = [NSData dataWithBytes:response.body.data() length:response.body.size()];
			if (!file || ![data writeToURL:file options:0 error:&error] || !putInPlace(file, target, &error)) failed();
			else PageSave{target.fileSystemRepresentation}.isThere();
		});
		return WKNavigationActionPolicyCancel;
	}

	// Files are written apart, and take the place of the old one in one step when they are complete. The system has
	// folders for that, on the same volume, also for a host in a sandbox, which may write to no other file.
	static NSURL *behind(NSURL *target, NSError **error) {
		std::string why;
		if (const auto file = pageSaveTarget(target.fileSystemRepresentation, why)) return fileUrl(*file);
		*error = [NSError errorWithDomain:NSCocoaErrorDomain
		                             code:NSFileWriteInvalidFileNameError
		                         userInfo:@{NSLocalizedDescriptionKey : string(why)}];
		return nil;
	}
	static NSURL *placeFor(NSURL *target, NSError **error) {
		auto *folder = [[NSFileManager defaultManager] URLForDirectory:NSItemReplacementDirectory
		                                                      inDomain:NSUserDomainMask
		                                             appropriateForURL:target
		                                                        create:YES
		                                                         error:error];
		return [folder URLByAppendingPathComponent:target.lastPathComponent];
	}
	static bool putInPlace(NSURL *file, NSURL *target, NSError **error) {
		auto *files = [NSFileManager defaultManager];
		// from a third party's page: the system is to look at it before it runs
		auto *origin = @{
			(__bridge NSString *)kLSQuarantineTypeKey : (__bridge NSString *)kLSQuarantineTypeOtherDownload,
			(__bridge NSString *)kLSQuarantineAgentNameKey : NSProcessInfo.processInfo.processName,
		};
		bool done = [file setResourceValue:origin forKey:NSURLQuarantinePropertiesKey error:error];
		struct stat made, old;
		if (done && lstat(file.fileSystemRepresentation, &made) != 0) done = false;
		else if (done && !behind(target, error)) done = false; // something else came there in the meantime
		else if (done && lstat(target.fileSystemRepresentation, &old) != 0) {
			done = [files moveItemAtURL:file toURL:target error:error];
		} else if (done) {
			chmod(file.fileSystemRepresentation, old.st_mode & 0777); // who may read it stays as it was
			done = [files replaceItemAtURL:target
			                 withItemAtURL:file
			                backupItemName:nil
			                       options:NSFileManagerItemReplacementUsingNewMetadataOnly
			              resultingItemURL:nil
			                         error:error];
		}
		[files removeItemAtURL:file.URLByDeletingLastPathComponent error:nil];
		// a yes that left the old file would go unnoticed
		return done && lstat(target.fileSystemRepresentation, &old) == 0 && old.st_size == made.st_size;
	}
	static NSString *whyNotSaved(NSURL *target, NSError *error) {
		auto *text = [NSString stringWithFormat:@"“%@” couldn’t be saved.", target.lastPathComponent];
		// WebKit's own are numbers ("NSURLErrorDomain error -999" for a full disk)
		if (error && ![error.domain isEqualToString:NSURLErrorDomain])
			text = [text stringByAppendingFormat:@"\n%@", error.localizedDescription];
		return text;
	}
	void notSaved(NSURL *target, NSError *error) {
		auto *text = whyNotSaved(target, error);
		requests.tell([=, this] { tellUser(text); }, [=, this] { notice(*core, text); });
	}
	// Whether we hear when the user closes it
	bool tellUser(NSString *text) {
		if (view.window || dialogs.message) {
			message(PageDialogs::Kind::alert, text, nil, [](Answer) {});
			return true;
		}
		const auto page = core; // the host may close us in there
		notice(*page, text);
		return false;
	}
	// Without a window of ours: the system shows it, and nobody waits for it
	static void notice(const PageCore &page, NSString *text) {
		if (page.notice(string(text))) return;
		const auto &options = page.options;
		auto *title = string(options.pluginName.empty() ? options.pluginId : options.pluginName);
		CFUserNotificationDisplayNotice(0, kCFUserNotificationCautionAlertLevel, nullptr, nullptr, nullptr,
		    (__bridge CFStringRef)title, (__bridge CFStringRef)text, nullptr);
	}

	// WebKit's own downloads (of blobs, say). They go on if our view is closed: the download keeps its delegate.
	static constexpr char kDelegate = 0, kSave = 0, kTarget = 0, kFile = 0, kAgain = 0, kNotice = 0;
	API_AVAILABLE(macos(11.3)) static void follow(WKDownload *download, id delegate) {
		objc_setAssociatedObject(download, &kDelegate, delegate, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
		download.delegate = delegate;
	}
	PageDownloads downloads;
	bool checking = false;
	void checkLater() {
		if (std::exchange(checking, true)) return;
		id mine = delegate;
		dispatch_after(
		    dispatch_time(DISPATCH_TIME_NOW, PageDownloads::again * NSEC_PER_MSEC), dispatch_get_main_queue(), ^{
			    if (auto *owner = ownerOf(mine)) owner->check();
		    });
	}
	void refuse(const std::string &name) {
		requests.refuse(name);
		if (requests.waitsRefused()) checkLater();
	}
	void check() {
		std::vector<std::string> missing, lost;
		downloads.check(missing, lost);
		for (const auto &name : lost) requests.refuse(name);
		checking = false;
		if (downloads.count() || requests.waitsRefused()) checkLater();
		id mine = delegate;
		if (@available(macOS 11.3, *))
			for (const auto &url : missing)
				[view startDownloadUsingRequest:[NSURLRequest requestWithURL:[NSURL URLWithString:string(url)]]
				              completionHandler:^(WKDownload *download) {
					              objc_setAssociatedObject(download, &kAgain, @YES, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
					              follow(download, mine);
				              }];
		if (requests.hasRefused())
			requests.tellRefused([this](const std::string &name, int more, bool cancelled) {
				return tellUser(string(core->notAskedToSave(name, more, cancelled)));
			}); // may close us
	}
	API_AVAILABLE(macos(11.3)) void save(WKDownload *download, NSString *suggested, void (^handler)(NSURL *)) {
		const auto url = string(download.originalRequest.URL.absoluteString);
		const bool again = objc_getAssociatedObject(download, &kAgain) != nil;
		const auto known = downloads.has(url) || again ? "" : core->takeDownloadName(url, string(suggested));
		const auto wanted = downloads.take(url, again, {known});
		if (!wanted) return handler(nil);
		const auto page = core;
		saveFile(*wanted, ^(NSURL *target) {
			NSError *error = nil;
			auto *asked = target;
			if (target) target = behind(target, &error);
			auto *file = target ? placeFor(target, &error) : nil;
			objc_setAssociatedObject(download, &kTarget, target, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
			objc_setAssociatedObject(download, &kFile, file, OBJC_ASSOCIATION_RETAIN_NONATOMIC);
			if (file) {
				const auto underway = std::make_shared<PageSave>(target.fileSystemRepresentation);
				objc_setAssociatedObject(
				    download, &kSave, ^PageSave *() { return underway.get(); }, OBJC_ASSOCIATION_COPY_NONATOMIC);
			}
			objc_setAssociatedObject(
			    download, &kNotice, ^(NSString *text) { notice(*page, text); }, OBJC_ASSOCIATION_COPY_NONATOMIC);
			handler(file); // nil: cancelled
			if (!error) return;
			if (page->closed) notice(*page, whyNotSaved(asked, error));
			else notSaved(asked, error);
		});
	}
	API_AVAILABLE(macos(11.3)) static void ended(WKDownload *download, MacPageView *owner, NSError *error) {
		NSURL *target = objc_getAssociatedObject(download, &kTarget),
		      *file = objc_getAssociatedObject(download, &kFile);
		if (!file) return; // refused before
		PageSave * (^underway)() = objc_getAssociatedObject(download, &kSave);
		objc_setAssociatedObject(download, &kSave, nil, OBJC_ASSOCIATION_COPY_NONATOMIC); // gone when we return
		if (error || underway()->isReplaced()) {
			[[NSFileManager defaultManager] removeItemAtURL:file.URLByDeletingLastPathComponent error:nil];
			if (underway()->isReplaced()) return;
		} else if (putInPlace(file, target, &error)) return underway()->isThere();
		if (owner) return owner->notSaved(target, error);
		void (^tell)(NSString *) = objc_getAssociatedObject(download, &kNotice);
		tell(whyNotSaved(target, error));
	}

	void crashed() {
		const auto now = NSProcessInfo.processInfo.systemUptime;
		answerPoll(nil); // nobody is there: what is sent from now on waits
		core->resend();
		if (now - std::exchange(lastCrash, now) > 10) load(); // not again and again
	}

	// --- requests to the user ---

	PageRequests requests;
	using Ask = PageRequests::Ask;
	using Answer = std::optional<std::string>;

	void showPanel(NSSavePanel *panel) {
		// not a sheet, which hosts' floating windows may not take, but above them
		if (view.window) panel.level = std::max<NSWindowLevel>(panel.level, view.window.level + 1);
	}

	void openFiles(WKOpenPanelParameters *parameters, void (^handler)(NSArray<NSURL *> *)) {
		if (!requests.allows(Ask::openFiles)) return handler(nil);
		const auto answer = [handler](PageDialogs::Files files) {
			auto *urls = [NSMutableArray array];
			for (const auto &file : files) [urls addObject:fileUrl(file)];
			handler(urls.count ? urls : nil);
		};
		if (const auto open = dialogs.openFiles) // a copy: it may close us
			return open(parameters.allowsMultipleSelection, parameters.allowsDirectories,
			    requests.add<PageDialogs::Files>(Ask::openFiles, answer));
		auto *panel = [NSOpenPanel openPanel];
		panel.allowsMultipleSelection = parameters.allowsMultipleSelection;
		panel.canChooseDirectories = parameters.allowsDirectories;
		panel.canChooseFiles = YES;
		auto finish = requests.add<PageDialogs::Files>(Ask::openFiles, answer, [panel] { [panel cancel:nil]; });
		showPanel(panel);
		[panel beginWithCompletionHandler:^(NSModalResponse response) {
			PageDialogs::Files files;
			if (response == NSModalResponseOK)
				for (NSURL *url in panel.URLs) files.emplace_back(url.fileSystemRepresentation);
			finish(std::move(files));
		}];
	}

	void saveFile(const PageFile &wanted, void (^handler)(NSURL *)) {
		const std::function<void(std::filesystem::path)> answer = [handler](std::filesystem::path file) {
			handler(file.empty() ? nil : fileUrl(file));
		};
		const auto file = wanted.click ? wanted : requests.claim(wanted.name, downloads.count());
		if (file.click)
			return requests.saveFor(
			    file, [=, this, name = file.name] { showSavePanel(string(name), answer); }, [=] { answer({}); });
		answer({});
		refuse(wanted.name);
	}
	void showSavePanel(NSString *name, std::function<void(std::filesystem::path)> answer) {
		if (const auto save = dialogs.saveFile) return save(string(name), requests.add(Ask::save, answer));
		auto *panel = [NSSavePanel savePanel];
		panel.nameFieldStringValue = name;
		panel.canCreateDirectories = YES;
		auto finish = requests.add(Ask::save, answer, [panel] { [panel cancel:nil]; });
		showPanel(panel);
		[panel beginWithCompletionHandler:^(NSModalResponse response) {
			finish(response == NSModalResponseOK ? std::filesystem::path{panel.URL.fileSystemRepresentation}
			                                     : std::filesystem::path{});
		}];
	}

	void ask(PageDialogs::Kind kind, NSString *text, NSString *defaultAnswer, WKFrameInfo *frame,
	    std::function<void(Answer)> answer) {
		if (!frame.mainFrame || !requests.allows(Ask::message)) return answer({});
		message(kind, text, defaultAnswer, std::move(answer));
	}
	void message(PageDialogs::Kind kind, NSString *text, NSString *defaultAnswer, std::function<void(Answer)> answer) {
		const bool isAlert = kind == PageDialogs::Kind::alert;
		const auto type = isAlert ? Ask::alert : Ask::message;
		if (const auto show = dialogs.message)
			return show(kind, string(text), string(defaultAnswer), requests.add<Answer>(type, answer));
		if (!view.window) return answer({});
		auto *alert = [[NSAlert alloc] init];
		alert.messageText = string(pageDialogText(string(text)));
		[alert addButtonWithTitle:@"OK"];
		if (!isAlert) [alert addButtonWithTitle:@"Cancel"];
		NSTextField *field = nil;
		if (kind == PageDialogs::Kind::prompt) {
			field = [[NSTextField alloc] initWithFrame:NSMakeRect(0, 0, 260, 24)];
			field.stringValue = defaultAnswer ? defaultAnswer : @"";
			alert.accessoryView = field;
			alert.window.initialFirstResponder = field;
		}
		NSWindow *parent = view.window;
		auto finish = requests.add<Answer>(
		    type, answer, [parent, alert] { [parent endSheet:alert.window returnCode:NSModalResponseCancel]; });
		[alert beginSheetModalForWindow:parent
		              completionHandler:^(NSModalResponse response) {
			              const bool ok = response == NSAlertFirstButtonReturn;
			              finish(ok ? Answer{field ? string(field.stringValue) : std::string{}} : Answer{});
		              }];
	}

	// Keys the page doesn't use come back to us from WebKit as the same event, and go on to the host. Releases don't:
	// they go to whoever got the press, so that no note hangs on a host's typing keyboard.
	NSEvent *lastPress = nil;
	NSMutableSet<NSNumber *> *hostKeys = [NSMutableSet set];
	void keyDown(NSEvent *event) {
		if (event == lastPress) [hostKeys addObject:@(event.keyCode)];
		else if (!event.ARepeat) requests.userInput();
		lastPress = event;
	}
	bool isHostKey(NSEvent *event) {
		const bool pressed = [hostKeys containsObject:@(event.keyCode)];
		[hostKeys removeObject:@(event.keyCode)];
		return pressed;
	}

	// Cmd+C and the like. Hosts often have no Edit menu, which is where WebKit expects them to come from.
	bool editKey(NSEvent *event) {
		if (!core->editing || event.type != NSEventTypeKeyDown) return false;
		auto *focus = view.window.firstResponder;
		if (![focus isKindOfClass:[NSView class]] || ![(NSView *)focus isDescendantOf:view]) return false;
		const auto flags = event.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagShift |
		                                             NSEventModifierFlagOption | NSEventModifierFlagControl);
		const auto key = string(event.charactersIgnoringModifiers.lowercaseString);
		SEL action = nil;
		if (flags == NSEventModifierFlagCommand) {
			if (key == "c") action = @selector(copy:);
			if (key == "x") action = @selector(cut:);
			if (key == "v") action = @selector(paste:);
			if (key == "a") action = @selector(selectAll:);
			if (key == "z") action = NSSelectorFromString(@"undo:");
		} else if (flags == (NSEventModifierFlagCommand | NSEventModifierFlagShift) && key == "z") {
			action = NSSelectorFromString(@"redo:");
		}
		return action && [NSApp sendAction:action to:view from:view];
	}

	template <class Result>
	static Result callSuper(id self, SEL name, NSEvent *event) {
		objc_super super{self, [WKWebView class]};
		return reinterpret_cast<Result (*)(objc_super *, SEL, NSEvent *)>(objc_msgSendSuper)(&super, name, event);
	}
	static Class viewClass() {
		static const Class made = [] {
			ClassMaker maker{[WKWebView class], "WclapPageView"};
			// the click that brings the window to the front already turns the knob
			maker.override(@selector(acceptsFirstMouse:), ^BOOL(id, NSEvent *) { return YES; });
			maker.override(
			    @selector(willOpenMenu:withEvent:), ^(id, NSMenu *menu, NSEvent *) { [menu removeAllItems]; });
			for (const SEL mouse : { @selector(mouseDown:), @selector(mouseUp:) })
				maker.override(mouse, ^(id self, NSEvent *event) {
					if (auto *owner = ownerOf(self)) {
						if (mouse == @selector(mouseDown:)) owner->requests.userInput();
						else owner->requests.userInputEnds();
					}
					callSuper<void>(self, mouse, event);
				});
			maker.override(@selector(keyDown:), ^(id self, NSEvent *event) {
				if (auto *owner = ownerOf(self)) owner->keyDown(event);
				callSuper<void>(self, @selector(keyDown:), event);
			});
			maker.override(@selector(keyUp:), ^(id self, NSEvent *event) {
				auto *owner = ownerOf(self);
				auto *host = owner && owner->isHostKey(event) ? ((NSView *)self).nextResponder : nil;
				callSuper<void>(self, @selector(keyUp:), event);
				[host keyUp:event];
			});
			// The page comes first: WebKit takes the key, and sends it again if the page didn't use it
			maker.override(@selector(performKeyEquivalent:), ^BOOL(id self, NSEvent *event) {
				if (callSuper<BOOL>(self, @selector(performKeyEquivalent:), event)) return YES;
				auto *owner = ownerOf(self);
				return owner && owner->editKey(event);
			});
			return maker.finish();
		}();
		return made;
	}

	static Class delegateClass() {
		static const Class made = [] {
			ClassMaker maker{[NSObject class], "WclapPageDelegate"};

			Protocol *files = @protocol(WKURLSchemeHandler);
			maker.method(
			    files, @selector(webView:startURLSchemeTask:), ^(id self, WKWebView *, id<WKURLSchemeTask> task) {
				    if (auto *owner = ownerOf(self)) owner->serve(task);
			    });
			maker.method(files, @selector(webView:stopURLSchemeTask:), ^(id, WKWebView *, id<WKURLSchemeTask>){});

			maker.method(@protocol(WKScriptMessageHandlerWithReply),
			    @selector(userContentController:didReceiveScriptMessage:replyHandler:),
			    ^(id self, WKUserContentController *, WKScriptMessage *message, Reply reply) {
				    if (auto *owner = ownerOf(self)) owner->scriptMessage(message, reply);
				    else reply(nil, nil);
			    });

			Protocol *navigation = @protocol(WKNavigationDelegate);
			maker.method(navigation, @selector(webView:decidePolicyForNavigationAction:decisionHandler:),
			    ^(id self, WKWebView *, WKNavigationAction *action, void (^decide)(WKNavigationActionPolicy)) {
				    auto *owner = ownerOf(self);
				    decide(owner ? owner->decide(action) : WKNavigationActionPolicyCancel);
			    });
			maker.method(navigation, @selector(webViewWebContentProcessDidTerminate:), ^(id self, WKWebView *) {
				if (auto *owner = ownerOf(self)) owner->crashed();
			});
			if (@available(macOS 11.3, *)) {
				maker.method(navigation, @selector(webView:decidePolicyForNavigationResponse:decisionHandler:),
				    ^(id, WKWebView *, WKNavigationResponse *response, void (^decide)(WKNavigationResponsePolicy)) {
					    decide(response.canShowMIMEType ? WKNavigationResponsePolicyAllow
					           : response.forMainFrame  ? WKNavigationResponsePolicyDownload
					                                    : WKNavigationResponsePolicyCancel);
				    });
				maker.method(navigation, @selector(webView:navigationAction:didBecomeDownload:),
				    ^(id self, WKWebView *, WKNavigationAction *, WKDownload *download) { follow(download, self); });
				maker.method(navigation, @selector(webView:navigationResponse:didBecomeDownload:),
				    ^(id self, WKWebView *, WKNavigationResponse *, WKDownload *download) { follow(download, self); });
				maker.method(@protocol(WKDownloadDelegate),
				    @selector(download:decideDestinationUsingResponse:suggestedFilename:completionHandler:),
				    ^(id self, WKDownload *download, NSURLResponse *, NSString *name, void (^handler)(NSURL *)) {
					    if (auto *owner = ownerOf(self)) owner->save(download, name, handler);
					    else handler(nil);
				    });
				maker.method(@protocol(WKDownloadDelegate), @selector(downloadDidFinish:),
				    ^(id self, WKDownload *download) { ended(download, ownerOf(self), nil); });
				maker.method(@protocol(WKDownloadDelegate), @selector(download:didFailWithError:resumeData:),
				    ^(id self, WKDownload *download, NSError *error, NSData *) {
					    ended(download, ownerOf(self), error);
				    });
			}

			Protocol *ui = @protocol(WKUIDelegate);
			maker.method(ui, @selector(webView:createWebViewWithConfiguration:forNavigationAction:windowFeatures:),
			    ^WKWebView *(
			        id self, WKWebView *, WKWebViewConfiguration *, WKNavigationAction *action, WKWindowFeatures *) {
				    if (auto *owner = ownerOf(self)) owner->newWindow(action);
				    return nil;
			    });
			maker.method(ui, @selector(webView:runOpenPanelWithParameters:initiatedByFrame:completionHandler:),
			    ^(id self, WKWebView *, WKOpenPanelParameters *parameters, WKFrameInfo *frame,
			        void (^handler)(NSArray<NSURL *> *)) {
				    auto *owner = ownerOf(self);
				    if (owner && frame.mainFrame) owner->openFiles(parameters, handler);
				    else handler(nil);
			    });
			using Kind = PageDialogs::Kind;
			maker.method(ui, @selector(webView:runJavaScriptAlertPanelWithMessage:initiatedByFrame:completionHandler:),
			    ^(id self, WKWebView *, NSString *text, WKFrameInfo *frame, void (^handler)(void)) {
				    if (auto *owner = ownerOf(self))
					    owner->ask(Kind::alert, text, nil, frame, [=](Answer) { handler(); });
				    else handler();
			    });
			maker.method(ui,
			    @selector(webView:runJavaScriptConfirmPanelWithMessage:initiatedByFrame:completionHandler:),
			    ^(id self, WKWebView *, NSString *text, WKFrameInfo *frame, void (^handler)(BOOL)) {
				    if (auto *owner = ownerOf(self))
					    owner->ask(Kind::confirm, text, nil, frame, [=](Answer given) { handler(given.has_value()); });
				    else handler(NO);
			    });
			maker.method(ui,
			    @selector(
			        webView:runJavaScriptTextInputPanelWithPrompt:defaultText:initiatedByFrame:completionHandler:),
			    ^(id self, WKWebView *, NSString *text, NSString *defaultAnswer, WKFrameInfo *frame,
			        void (^handler)(NSString *)) {
				    if (auto *owner = ownerOf(self))
					    owner->ask(Kind::prompt, text, defaultAnswer, frame,
					        [=](Answer given) { handler(given ? string(*given) : nil); });
				    else handler(nil);
			    });
			if (Protocol *secret = objc_getProtocol("WKUIDelegatePrivate"))
				maker.method(secret, NSSelectorFromString(@"_webViewDidRequestPointerLock:completionHandler:"),
				    ^(id, WKWebView *, void (^handler)(BOOL)) { handler(YES); });
			return maker.finish();
		}();
		return made;
	}
};

} // namespace

std::unique_ptr<PageView> PageView::create(PageOptions options) {
	if (![NSThread isMainThread]) return nullptr;
	if (@available(macOS 11.0, *)) return std::make_unique<MacPageView>(std::move(options));
	return nullptr;
}
const char *PageView::windowApi() { return "cocoa"; }
void PageView::pump() {}

} // namespace wclap_bridge
