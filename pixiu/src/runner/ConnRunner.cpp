#include "pch.h"

#include "runner/ConnRunner.h"
#include "conn/ExchangeConn.h"
#include "notify/Notify.h"
#include "model/dealing/ExchangeRequest.h"
#include "model/dealing/MarketingDealing.h"
#include "model/Timer.h"

#include <windows.h>
#include <mmsystem.h>
#pragma comment(lib, "Winmm.lib")

std::atomic_bool g_breakTag(false);
static VOID CALLBACK TimerCallbackFunc(UINT uTimerID, UINT uMsg, DWORD_PTR dwUser, DWORD_PTR dw1, DWORD_PTR dw2) {
	TimerCallback* parameter = (TimerCallback*)dwUser;
	TriggerTimer* timerPtr = parameter->GetTimerPtr();

	if (g_breakTag.load(std::memory_order_relaxed)) {
		parameter->ResetOrderSet();
		return;
	}
	
	Log::Info(fmt::format("ConnRunnerHandler: callback start, TotalCnts[{}]", timerPtr->MaxLoopCnts));
	if (TriggerTimer::DELAY == timerPtr->GetType()) {
		parameter->Callback();
		// ...
		return;
	}
	else {
		const bool isAwakeTimer = (timerPtr->GetType() == TriggerTimer::AWAKE);
		const uint32_t awakePeriodUs = timerPtr->GetAwakePeriod();
		const uint32_t targetPeriodUs = timerPtr->GetTargetPeriod();
		const double startHz = 1'000'000.0 / awakePeriodUs;	// 起始频率
		const double maxHz = 1'000'000.0 / targetPeriodUs;	// 最高频率

		constexpr uint32_t kBreathEvery = 8;
		constexpr uint32_t kBreathPeriodUs = 480;

		// 缓存 QPC 频率，避免每次回调系统调用
		static const LONGLONG kFreq = [] {
			LARGE_INTEGER f{};
			QueryPerformanceFrequency(&f);
			return f.QuadPart;
		}();

		const auto toTicks = [](uint32_t periodUs) -> int64_t {
			return (static_cast<int64_t>(periodUs) * kFreq + 999'999) / 1'000'000;
		};

		const int64_t targetPeriodTicks = toTicks(targetPeriodUs);
		const int64_t breathPeriodTicks = toTicks(kBreathPeriodUs);
		const bool breathEnabled = (targetPeriodUs < kBreathPeriodUs);

		// 预计算ramp各档periodUs，循环内直接查表
		uint32_t rampSteps = 0;
		uint32_t completedRampSteps = 0;
		std::vector<uint32_t> rampPeriods;
		if (isAwakeTimer) {
			rampSteps = timerPtr->AwakeCnts > 0 ? static_cast<uint32_t>(timerPtr->AwakeCnts) : 0;			
			rampPeriods.resize(rampSteps);
			for (uint32_t i = 0; i + 1 < rampSteps; ++i) {
				const double ratio = static_cast<double>(i) / (rampSteps - 1);
				const double currentHz = startHz + (maxHz - startHz) * ratio;
				rampPeriods[i] = static_cast<uint32_t>(std::ceil(1'000'000.0 / currentHz));
			}
			rampPeriods[rampSteps - 1] = targetPeriodUs;			
		}

		LARGE_INTEGER begin{};
		LARGE_INTEGER end{};

		if (timerPtr->MaxLoopCnts > 0 && !g_breakTag.load(std::memory_order_relaxed)) {
			const auto beforeCnts = timerPtr->MaxLoopCnts;
			parameter->Callback();
			if (isAwakeTimer && timerPtr->MaxLoopCnts < beforeCnts) {
				++completedRampSteps;
			}
			QueryPerformanceCounter(&begin);
		}	// 触发Timer立即调用一次，然后开始计算下一次间隔

		// ---- ramp 阶段：频率递增，不呼吸 ----
		if (isAwakeTimer && rampSteps > 1) {
			while (completedRampSteps < rampSteps && timerPtr->MaxLoopCnts > 0 && !g_breakTag.load(std::memory_order_relaxed)) {
				const uint32_t periodUs = rampPeriods[completedRampSteps];
				const int64_t periodTicks = toTicks(periodUs);

				while (!g_breakTag.load(std::memory_order_relaxed)) {
					QueryPerformanceCounter(&end);
					if (end.QuadPart - begin.QuadPart >= periodTicks) break;
					_mm_pause();
				}
				if (g_breakTag.load(std::memory_order_relaxed)) break;

				const auto beforeCnts = timerPtr->MaxLoopCnts;
				parameter->Callback();
				if (timerPtr->MaxLoopCnts < beforeCnts && completedRampSteps < rampSteps) {
					++completedRampSteps;
					Log::Info(fmt::format("TimerCallbackFunc: callback running, remainCnts[{}] periodTicks[{}]", timerPtr->MaxLoopCnts, periodTicks));
				}
				QueryPerformanceCounter(&begin);
			}
		}

		// ---- 稳态阶段：targetPeriodUs + 呼吸 ----
		uint32_t successCounter = 0;
		while (timerPtr->MaxLoopCnts > 0 && !g_breakTag.load(std::memory_order_relaxed)) {
			int64_t periodTicks = targetPeriodTicks;
			bool breathPending = false;

			if (breathEnabled && successCounter > 0 && successCounter % kBreathEvery == 0) {
				Log::Info(fmt::format("TimerCallbackFunc: callback breath, loopCounter[{}]", successCounter));
				periodTicks = breathPeriodTicks;
				breathPending = true;
			}

			while (!g_breakTag.load(std::memory_order_relaxed)) {
				QueryPerformanceCounter(&end);
				if (end.QuadPart - begin.QuadPart >= periodTicks) break;
				_mm_pause();
			}
			if (g_breakTag.load(std::memory_order_relaxed)) break;

			parameter->Callback();
			++successCounter;
			QueryPerformanceCounter(&begin);

			if (breathPending) {
				successCounter = 0;
			}
		}

		g_breakTag.store(true, std::memory_order_relaxed);
		Log::Info(fmt::format("ConnRunnerHandler: callback stop, remainCnts[{}]", timerPtr->MaxLoopCnts));
	}
	parameter->ResetOrderSet();
}

void TimerCallback::Callback() {
	if (IsSGE(m_orderInfo[0]->Exchange)) {
		if (m_pTimer->MaxLoopCnts > 200) {
			if (m_isSwitch) {
				m_connection->InsertExOrder(*m_orderInfo[0]);
			}
			else {
				m_connection->InsertOrder(*m_orderInfo[0]);
			}
			m_isSwitch = !m_isSwitch;
			m_pTimer->MaxLoopCnts -= 1;
		}	// 试探单发20ms,占10单流量
		else if (m_pTimer->MaxLoopCnts > 142) {
			m_connection->InsertExOrder(*m_orderInfo[0]);
			m_connection->InsertOrder(*m_orderInfo[0]);
			m_pTimer->MaxLoopCnts -= 2;
		}	// 满频单发29ms,占58单流量
		else {
			m_connection->InsertExOrder(*m_orderInfo[0]);
			m_connection->InsertOrder(*m_orderInfo[0]);
			m_connection->InsertExOrder(*m_orderInfo[0]);
			m_pTimer->MaxLoopCnts -= 3;
		}	// 超频单发8ms,占最后32单流量

		if (nullptr != m_orderInfo[1]) {
			m_connection->InsertExOrder(*m_orderInfo[1]);
			m_connection->InsertOrder(*m_orderInfo[1]);
			m_pTimer->MaxLoopCnts -= 2;
		}
	}
	else {
		m_pTimer->MaxLoopCnts -= m_connection->InsertMultiOrders(m_orderInfo);
	}
}

void TimerCallback::ResetOrderSet() {
	m_connection->ResetOrderSet();
}

void ConnRunnerHandler::Handle(Data const& data) {
	switch (data.Type) {
	case DataType::Order: {
		OrderInfo const& orderInfo = *(OrderInfo*)data.Data;
		auto& conn = *m_conns[ConnIndex(orderInfo.Exchange)];
		conn.InsertOrder(orderInfo);
		break;
	}
	case DataType::Cancel: {
		OrderCancel const& action = *(OrderCancel*)data.Data;
		auto& conn = *m_conns[ConnIndex(action.GetExchange())];
		conn.CancelOrder(action);
		break;
	}
	case DataType::MarketingQuote: {
		MarketingOrderInfo const& order = *(MarketingOrderInfo*)data.Data;
		auto& conn = *m_conns[ConnIndex(order.Exchange)];
		conn.InsertMarketingOrder(order);
		break;
	}
	case DataType::MarketingCancel: {
		MarketingOrderCancel const& cancel = *(MarketingOrderCancel*)data.Data;
		auto& conn = *m_conns[ConnIndex(cancel.Exchange)];
		conn.CancelMarketingOrder(cancel);
		break;
	}
	case DataType::ConnCommand: {
		ConnCommand const& command = *(ConnCommand*)data.Data;
		onCommand(command);
		break;
	}
	case DataType::TimerCommand: {
		TimerCommand const& command = *(TimerCommand*)data.Data;
		onCommand(command);
		break;
	}
	default:
		throw ILLEGAL_MESSAGE_TYPE;
	}
}

void ConnRunnerHandler::onCommand(ConnCommand const& command) {
	switch (command.Type) {
	case ConnCommand::LOGIN: {
		m_conns[PlatformIndex(command.Platform)]->Login(command.Data);
		break;
	}
	case ConnCommand::LOGOUT: {
		m_conns[PlatformIndex(command.Platform)]->Release();
		break;
	}
	case ConnCommand::SET_CODE: {		// 易盛二次认证
		m_conns[PlatformIndex(command.Platform)]->SetVertificateCode(command.Data);
		break;
	}
	case ConnCommand::MARKET_SUBSCRIBE: {
		char const* instrumentCode = command.Data;
		m_conns[PlatformIndex(command.Platform)]->SubscribeQuote(instrumentCode);
		break;
	}
	case ConnCommand::FUND_QRY: {
		m_conns[PlatformIndex(command.Platform)]->QueryFund();
		break;
	}
	case ConnCommand::POSITION_QRY: {
		m_conns[PlatformIndex(command.Platform)]->QueryPosition();
		break;
	}
	case ConnCommand::ORDER_QRY: {
		m_conns[PlatformIndex(command.Platform)]->QueryOrder();
		break;
	}
	case ConnCommand::TRADE_QRY: {
		m_conns[PlatformIndex(command.Platform)]->QueryTrade();
		break;
	}
	default:
		throw ILLEGAL_MESSAGE_TYPE;
		break;
	}
}

void ConnRunnerHandler::onCommand(TimerCommand const& command) {
	if (nullptr == command.TimerPtr) {
		Log::Info(fmt::format("ConnRunner: DelTimer[{}] ID[{}] by 'Pause' command", (void*)m_callbackPtr, m_eventID));
		DelTimer();
		return;
	}	// 空指针是删除Timer指令

	TriggerTimer* timerPtr = command.TimerPtr;
	auto pExchConn = m_conns[ConnIndex(command.pInfo->Exchange)];
	if (0 == m_eventID) {
		m_callbackPtr = new TimerCallback(timerPtr, pExchConn, command.pInfo, command.pExInfo);
// 		Log::Info(fmt::format("ConnRunner: Create TimerPtr[{}]", (void*)m_callbackPtr));
	}
	else {
// 		Log::Info(fmt::format("ConnRunner: DelTimer[{}] ID[{}] by Restart", (void*)m_callbackPtr, m_eventID));
		DelTimer();
		m_callbackPtr = new TimerCallback(timerPtr, pExchConn, command.pInfo, command.pExInfo);
// 		Log::Info(fmt::format("ConnRunner: Create new TimerPtr[{}]", (void*)m_callbackPtr));
	}	// 只允许有一个Timer，重复Start的话会删掉老的Timer用新的替代

	// Remark: timeSetEvent函数最多支持提前1000s(16.6min)创建Timer，超过则创建失败
	m_eventID = timeSetEvent(timerPtr->GetDelay(), 0, (LPTIMECALLBACK)TimerCallbackFunc, (DWORD_PTR)m_callbackPtr, TIME_ONESHOT);
	if (m_eventID > 0) {
		Log::Info(fmt::format("ConnRunner: SetTimer[{}] success, ID[{}] Delay[{}] Awake[{},{}] Period[{},{}]", (void*)m_callbackPtr, 
			m_eventID, timerPtr->GetDelay(), timerPtr->GetAwakePeriod(), timerPtr->AwakeCnts, timerPtr->GetTargetPeriod(), timerPtr->MaxLoopCnts));
	}
	else {
		Log::Info(fmt::format("ConnRunner: SetTimer failed because of Delay[{}] is overflow", timerPtr->GetDelay()));
		return;
	}
}

void ConnRunnerHandler::DelTimer() {
	if (m_eventID) {
		timeKillEvent(m_eventID);
		Log::Info(fmt::format("KillEvent, ID[{}]", m_eventID));
		m_eventID = 0;
		delete m_callbackPtr;
		m_callbackPtr = nullptr;
	}
}
