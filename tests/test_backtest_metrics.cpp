#include "include/BacktestMetrics.h"

#include <gtest/gtest.h>

#include <cmath>

using mme::BacktestMetrics;

// ---- Drawdown -------------------------------------------------------

TEST(BacktestMetrics, DrawdownMonotoneIsZero) {
    BacktestMetrics m;
    for (int i = 0; i <= 5; ++i) {
        m.record_pnl(static_cast<std::int64_t>(i) * 1'000'000'000,
                     static_cast<double>(i) * 10.0);
    }
    EXPECT_DOUBLE_EQ(m.max_drawdown(), 0.0);
}

TEST(BacktestMetrics, DrawdownPeakToTrough) {
    // PnL trace: 10, 20, 5, 25 → peak 20 → trough 5 → drawdown 15.
    BacktestMetrics m;
    m.record_pnl(0, 10.0);
    m.record_pnl(1'000'000'000, 20.0);
    m.record_pnl(2'000'000'000,  5.0);
    m.record_pnl(3'000'000'000, 25.0);
    EXPECT_DOUBLE_EQ(m.max_drawdown(), 15.0);
}

TEST(BacktestMetrics, DrawdownSeesEquityBetweenTraceSamples) {
    // A dip and recovery between one-second samples is still a drawdown.
    BacktestMetrics m;
    m.record_pnl(0, 20.0);
    m.record_equity(12.0);
    m.record_equity(21.0);
    m.record_pnl(1'000'000'000, 21.0);
    EXPECT_DOUBLE_EQ(m.max_drawdown(), 8.0);
}

TEST(BacktestMetrics, DrawdownEmptyTraceIsZero) {
    BacktestMetrics m;
    EXPECT_DOUBLE_EQ(m.max_drawdown(), 0.0);
}

// ---- Sharpe ---------------------------------------------------------

TEST(BacktestMetrics, SharpeUndefinedBelowTwoSamples) {
    BacktestMetrics m;
    EXPECT_DOUBLE_EQ(m.sharpe_annualized(), 0.0);
    m.record_pnl(0, 1.0);
    EXPECT_DOUBLE_EQ(m.sharpe_annualized(), 0.0);
}

TEST(BacktestMetrics, SharpeConstantReturnsIsZero) {
    BacktestMetrics m;
    m.record_pnl(0, 0.0);
    m.record_pnl(1'000'000'000, 10.0);
    m.record_pnl(2'000'000'000, 21.0);
    EXPECT_DOUBLE_EQ(m.sharpe_annualized(100.0), 0.0);
}

TEST(BacktestMetrics, SharpeUsesEquityAndExcludesPartialClosingInterval) {
    BacktestMetrics m(1'000'000'000, 1.0);
    m.record_pnl(0, 0.0);
    m.record_pnl(1'000'000'000, 10.0);
    m.record_pnl(2'000'000'000, -1.0);
    m.record_pnl(2'800'000'000, 10000.0);
    // Equity 100 → 110 → 99 gives +10%, -10% and zero mean.
    EXPECT_DOUBLE_EQ(m.sharpe_annualized(100.0), 0.0);
}

TEST(BacktestMetrics, SharpeNegativeReturnsIsNegative) {
    BacktestMetrics m;
    for (int i = 0; i < 5; ++i) {
        m.record_pnl(static_cast<std::int64_t>(i) * 1'000'000'000,
                     100.0 - static_cast<double>(i));
    }
    EXPECT_LT(m.sharpe_annualized(), 0.0);
}

// ---- Adverse selection ---------------------------------------------

TEST(BacktestMetrics, AdverseSelectionBuyFavorableMove) {
    // MM buys at $100, mid rises to $100.05 after 100 ms.
    BacktestMetrics m;
    m.record_mid(0,                  100.00);
    m.record_mid(100'000'000,        100.05);
    m.record_fill(0, Side::BUY, 100.00, 10);
    const auto drifts = m.adverse_selection_dollars(100'000'000);
    ASSERT_EQ(drifts.size(), 1u);
    EXPECT_NEAR(drifts[0], 0.05, 1e-9);
    EXPECT_NEAR(m.avg_adverse_selection(100'000'000), 0.05, 1e-9);
}

TEST(BacktestMetrics, AdverseSelectionSellMoveAgainst) {
    // MM sells at $100, mid rises to $100.10 (BAD for SELL).
    BacktestMetrics m;
    m.record_mid(0,                  100.00);
    m.record_mid(100'000'000,        100.10);
    m.record_fill(0, Side::SELL, 100.00, 5);
    const auto drifts = m.adverse_selection_dollars(100'000'000);
    ASSERT_EQ(drifts.size(), 1u);
    EXPECT_NEAR(drifts[0], -0.10, 1e-9);
}

TEST(BacktestMetrics, MarkoutUsesLastKnownMidAndSkipsOneSidedBooks) {
    BacktestMetrics m;
    m.record_fill(10, Side::BUY, 100.0, 1);
    m.record_mid(10, 101.0);
    m.record_mid(10, 102.0);
    m.record_mid(30, std::numeric_limits<double>::quiet_NaN());
    m.record_mid(50, 105.0);
    EXPECT_DOUBLE_EQ(m.avg_adverse_selection(10), 2.0);
    EXPECT_TRUE(m.adverse_selection_dollars(25).empty());
    EXPECT_DOUBLE_EQ(m.avg_adverse_selection(40), 5.0);
}

TEST(BacktestMetrics, AdverseSelectionLookaheadOffEndExcluded) {
    BacktestMetrics m;
    m.record_mid(0, 100.00);
    m.record_fill(0, Side::BUY, 100.00, 1);
    // Window asks for mid @ 100 ms but trace ends at 0 → excluded.
    const auto drifts = m.adverse_selection_dollars(100'000'000);
    EXPECT_TRUE(drifts.empty());
    EXPECT_DOUBLE_EQ(m.avg_adverse_selection(100'000'000), 0.0);
}

// ---- Fill rate ------------------------------------------------------

TEST(BacktestMetrics, FillRateBasic) {
    BacktestMetrics m;
    for (int i = 0; i < 100; ++i) m.record_quote_posted();
    for (int i = 0; i < 5; ++i)
        m.record_fill(static_cast<std::int64_t>(i), Side::BUY, 100.0, 1);
    EXPECT_DOUBLE_EQ(m.fill_rate(), 0.05);
    EXPECT_EQ(m.fills_count(), 5u);
    EXPECT_EQ(m.quotes_posted(), 100u);
}

TEST(BacktestMetrics, FillRateZeroQuotesIsZero) {
    BacktestMetrics m;
    EXPECT_DOUBLE_EQ(m.fill_rate(), 0.0);
}
