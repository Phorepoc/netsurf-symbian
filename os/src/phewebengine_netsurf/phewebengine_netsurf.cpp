// Copyright The Phorepoc Authors
// SPDX-License-Identifier: GPL-2.0-only

// phewebengine_netsurf.cpp -- the ECom shell of the NetSurf web-engine package (GPL-2.0-only, with NetSurf; see phengine_ns.c).
// Interface 0xE7016B01 (phewebengine_ecom.h), implementation 0xE7016B11: the frontend (phebrowser) picks WebKit (0xE7016B10) first,
// then this. The engine itself is plain C (phengine_ns.c).
#include <e32std.h>
#include <e32base.h>
#include <e32debug.h>
#include <f32file.h>
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <ecom/implementationproxy.h>
#include <es_sock.h>
#include <es_enum.h>
#include <commdb.h>
#include <cdbcols.h>
#include <commdbconnpref.h>
#include <phorepoc/phewebengine_ecom.h>

extern "C" const PheWebEngineApi* PheNetSurfGetApi(unsigned aWanted);
extern "C" void phns_log(const char* aMsg);

// The connection stays up while the engine lives. setdefaultif only names the interface: Open C brings the connection up
// for the first socket and the network layer closes it again once its last socket is gone (idle timeout). The next fetch
// then failed in curl's resolver (CURLE_COULDNT_RESOLVE_HOST) or never connected (CURLE_OPERATION_TIMEDOUT): the first page
// loaded, every later one did not. Like the WebKit engine, hold an RConnection for the engine thread's lifetime: attach to a
// connection that is up, else start the wanted access point, else the system's default connection, as every program does.
// Called on the engine thread (the handles belong to it).
static RSocketServ gSockServ;
static RConnection gConn;
static TBool gConnOpen = EFalse;

static TUint32 IapByName(const TDesC& aName)
	{
	TUint32 iap = 0;
	CCommsDatabase* db = NULL;
	TRAPD(r, db = CCommsDatabase::NewL());
	if (r != KErrNone)
		return 0;
	CCommsDbTableView* v = NULL;
	TRAP(r, v = db->OpenViewMatchingTextLC(TPtrC(IAP), TPtrC(COMMDB_NAME), aName); CleanupStack::Pop(v));
	if (r == KErrNone)
		{
		if (v->GotoFirstRecord() == KErrNone)
			TRAP_IGNORE(v->ReadUintL(TPtrC(COMMDB_ID), iap));
		delete v;
		}
	delete db;
	return iap;
	}

// Starts gConn and waits, at most a minute (joining a wireless network takes a while) and not after aQuit was set: the
// browser that closes waits for the engine thread.
static TInt StartAndWait(TUint32 aIap, volatile int* aQuit)
	{
	RTimer timer;
	TInt r = timer.CreateLocal();
	if (r != KErrNone)
		return r;
	TCommDbConnPref pref;
	TRequestStatus st;
	if (aIap)
		{
		pref.SetIapId(aIap);
		pref.SetDialogPreference(ECommDbDialogPrefDoNotPrompt);
		gConn.Start(pref, st);
		}
	else
		gConn.Start(st);
	for (TInt i = 0; i < 240 && !*aQuit; ++i)
		{
		TRequestStatus tick;
		timer.After(tick, 250000);
		User::WaitForRequest(st, tick);
		if (st != KRequestPending)
			{
			timer.Cancel();
			User::WaitForRequest(tick);
			timer.Close();
			return st.Int();
			}
		}
	timer.Close();
	gConn.Close();					// ends the request
	User::WaitForRequest(st);
	return KErrTimedOut;
	}

// aIap: the wanted access point ("" = the default connection). aStart 0: only a connection that is up already.
// 1 = a connection is held from now on, aName[aCap] = the name of its access point; 0 = the held one is still up; negative = none.
extern "C" int phns_hold_connection(const char* aIap, int aStart, volatile int* aQuit, char* aName, int aCap)
	{
	TUint count = 0;
	if (gConnOpen)
		{
		if (gConn.EnumerateConnections(count) == KErrNone && count > 0)
			return 0;
		gConn.Close();				// it went down (out of range, switched off)
		gSockServ.Close();
		gConnOpen = EFalse;
		}
	TInt r = gSockServ.Connect();
	if (r != KErrNone)
		return r;
	r = gConn.Open(gSockServ);
	if (r != KErrNone)
		{
		gSockServ.Close();
		return r;
		}
	const char* how = "none up";
	r = gConn.EnumerateConnections(count);
	if (r == KErrNone && count > 0)
		{
		TPckgBuf<TConnectionInfo> info;
		r = gConn.GetConnectionInfo(1, info);
		if (r == KErrNone)
			r = gConn.Attach(info, RConnection::EAttachTypeNormal);
		how = "attach";
		}
	else if (aStart)
		{
		TBuf<32> name;
		TPtrC8 n8(reinterpret_cast<const TUint8*>(aIap), User::StringLength(reinterpret_cast<const TUint8*>(aIap)));
		name.Copy(n8.Left(32));
		const TUint32 iap = name.Length() ? IapByName(name) : 0;
		r = StartAndWait(iap, aQuit);
		how = iap ? "start" : "start default";
		}
	else
		r = KErrNotReady;
	TBuf<64> up;
	if (r == KErrNone)
		{
		_LIT(KIapName, "IAP\\Name");
		r = gConn.GetDesSetting(KIapName, up);
		}
	char b[96];
	sprintf(b, "ns: hold connection (%s, %d up) -> %d", how, (int)count, r);
	phns_log(b);
	if (r != KErrNone)
		{
		if (gConn.SubSessionHandle())
			gConn.Close();
		gSockServ.Close();
		return r;
		}
	TPtr8 out(reinterpret_cast<TUint8*>(aName), aCap - 1);
	out.Copy(up.Left(aCap - 1));
	aName[out.Length()] = 0;
	gConnOpen = ETrue;
	return 1;
	}

// trace: the serial log (Phorepoc), and C:\data\phenetsurf_trace.txt only when someone created that file (a device has no
// debug port; nothing is written to a user's disk unasked)
extern "C" void phns_log(const char* aMsg)
	{
	TPtrC8 p(reinterpret_cast<const TUint8*>(aMsg), Min((TInt)User::StringLength(reinterpret_cast<const TUint8*>(aMsg)), 239));
	RDebug::Printf("PH: [netsurf] %S", &p);   // (RDebug::Printf's %S takes an 8-bit descriptor)
	RFs fs;
	if (fs.Connect() != KErrNone)
		return;
	RFile f;
	TInt r = f.Open(fs, _L("C:\\data\\phenetsurf_trace.txt"), EFileWrite | EFileShareAny);
	if (r == KErrNone)
		{
		TInt pos = 0;
		f.Seek(ESeekEnd, pos);
		TBuf8<260> line;
		line.Format(_L8("%d "), User::NTickCount());
		line.Append(p);
		line.Append(_L8("\r\n"));
		f.Write(line);
		f.Close();
		}
	fs.Close();
	}

// Heap monitor: the process heap (Open C's malloc is User::Alloc, so NetSurf, curl and OpenSSL all live on it) as bytes
// allocated now, the peak, the committed size and the max; phns_heap_alloc() for one-off measurements (the CA chain).
extern "C" long phns_heap_alloc(void)
	{
	TInt total = 0;
	User::AllocSize(total);
	return total;
	}

// One line at most every 5 s, and only when the allocated bytes moved by 64 KB or more since the last line (an idle engine
// logs nothing). aLive = open curl sockets (the page's connections), aHandshakes = TLS sessions set up so far.
extern "C" void phns_heap_tick(int aLive, int aHandshakes)
	{
	static TInt peak = 0, last = -1;
	static TUint lastTick = 0;
	TInt total = 0;
	User::AllocSize(total);
	if (total > peak)
		peak = total;
	TUint now = User::NTickCount();   // ms on Phorepoc
	if (last >= 0 && (now - lastTick < 5000 || Abs(total - last) < 65536))
		return;
	RHeap& h = User::Heap();
	TBuf8<200> b;
	b.Format(_L8("ns: heap %d KB (peak %d KB) committed %d KB max %d KB; tls live %d, sessions %d"),
		total >> 10, peak >> 10, h.Size() >> 10, h.MaxLength() >> 10, aLive, aHandshakes);
	b.Append(TChar(0));
	phns_log(reinterpret_cast<const char*>(b.Ptr()));
	last = total;
	lastTick = now;
	}

// Crash finder (a device has no debug port and no crash log): an exception handler on the engine threads. On a fault it
// logs the plug-in's runtime address of phns_log (to rebase the link map) and every stack word that points into the plug-in's
// code (the faulting pc/lr are among them: the kernel builds the exception frame on this stack), then lets the fault proceed.
// Addresses are pointer-sized (uintptr_t; printed as 64-bit, %Lx): on a 64-bit build a 32-bit copy of the stack pointer
// faulted inside this handler and hid the real fault.
static void FaultHandler(TExcType aType)
	{
	User::SetExceptionHandler(NULL, 0);           // a second fault panics as usual
	// read through a volatile: folded into the range test below, phns_log +/- 16 MB became a 32-bit absolute
	// relocation that the x32 link could not encode
	volatile uintptr_t anchorV = (uintptr_t)&phns_log;
	const uintptr_t anchor = anchorV;
	TBuf8<240> b;
	b.Format(_L8("FAULT exc=%d phns_log=0x%Lx memcpy=0x%Lx fopen=0x%Lx malloc=0x%Lx sp=0x%Lx"), (TInt)aType, (TUint64)anchor,
	         (TUint64)(uintptr_t)&memcpy, (TUint64)(uintptr_t)&fopen, (TUint64)(uintptr_t)&malloc, (TUint64)(uintptr_t)&b);
	b.Append(TChar(0));
	phns_log((const char*)b.Ptr());
	TThreadStackInfo si;
	const uintptr_t sp = (uintptr_t)&b;
	const TInt sr = RThread().StackInfo(si);
	uintptr_t top = (sp & ~(uintptr_t)7) + 0x6000;   // no stack info: scan 24 KB above sp
	if (sr == KErrNone && (uintptr_t)si.iBase > sp && (uintptr_t)si.iBase < top)
		top = (uintptr_t)si.iBase;
	b.Format(_L8("FAULT stackinfo r=%d base=0x%Lx limit=0x%Lx scan to 0x%Lx"), sr, (TUint64)(uintptr_t)si.iBase,
	         (TUint64)(uintptr_t)si.iLimit, (TUint64)top);
	b.Append(TChar(0));
	phns_log((const char*)b.Ptr());
	for (uintptr_t a = sp & ~(uintptr_t)31; a < top; a += 32)      // the whole used stack, raw, 8 words a line
		{
		const TUint* q = (const TUint*)a;
		b.Format(_L8("RAW %Lx: %08x %08x %08x %08x %08x %08x %08x %08x"), (TUint64)a, q[0], q[1], q[2], q[3], q[4], q[5], q[6], q[7]);
		b.Append(TChar(0));
		phns_log((const char*)b.Ptr());
		}
	// every stack slot that holds an address within 16 MB of this plug-in's code (the faulting pc/lr are among them: the
	// kernel builds the exception frame on this stack)
	TInt n = 0;
	for (uintptr_t a = sp & ~(uintptr_t)(sizeof(uintptr_t) - 1); a < top && n < 200; a += sizeof(uintptr_t))
		{
		const uintptr_t w = *(const uintptr_t*)a;
		const intptr_t d = (intptr_t)(w - anchor);
		if (d > -0x1000000 && d < 0x1000000)
			{
			b.Format(_L8("FAULT stk+0x%x 0x%Lx (anchor%+d)"), (TInt)(a - sp), (TUint64)w, (TInt)d);
			b.Append(TChar(0));
			phns_log((const char*)b.Ptr());
			n++;
			}
		}
	}

extern "C" void phns_install_fault_logger(void)
	{
	User::SetExceptionHandler(FaultHandler, KExceptionFault);
	}

namespace
{
class CNetSurfEngine : public CPheWebEnginePlugin
	{
public:
	static CNetSurfEngine* NewL() { return new (ELeave) CNetSurfEngine; }
	const PheWebEngineApi* Api() { return PheNetSurfGetApi(PHE_WEBENGINE_VERSION); }
	};

const TImplementationProxy KImplementationTable[] =
	{
	IMPLEMENTATION_PROXY_ENTRY(0xE7016B11, CNetSurfEngine::NewL)
	};
}

EXPORT_C const TImplementationProxy* ImplementationGroupProxy(TInt& aTableCount)
	{
	aTableCount = sizeof(KImplementationTable) / sizeof(TImplementationProxy);
	return KImplementationTable;
	}
