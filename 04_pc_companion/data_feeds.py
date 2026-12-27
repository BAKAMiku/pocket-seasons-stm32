"""
桌面四季（Pocket Seasons）PC 伴侣端后台实时数据源：
  1. WeatherFeed : IP 定位 + Open-Meteo 实时天气（wttr.in 自动降级），每 10 分钟刷新
  2. MarketFeed  : 6 标的实时行情（A50 / QQQ / DJI / BTC / ETH / USD/CNY）+ 10 点分时 Sparkline，每 20 秒刷新
"""

from __future__ import annotations

import json
import threading
import time
import urllib.request
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from typing import List, Optional, Tuple

UA_HEADER = {"User-Agent": "Mozilla/5.0 (Windows NT 10.0; Win64; x64) AppleWebKit/537.36"}


def _http_get_json(url: str, timeout: float = 6.0) -> dict:
    req = urllib.request.Request(url, headers=UA_HEADER)
    with urllib.request.urlopen(req, timeout=timeout) as resp:
        return json.loads(resp.read().decode("utf-8", errors="replace"))


def _resample_spark(values: List[float], n: int = 10) -> List[int]:
    """将原始价格序列重采样并归一化到 8..95，供 LCD 迷你 Sparkline 展示。"""
    clean = [float(v) for v in values if v is not None and v == v and v > 0]
    if not clean:
        return [50] * n
    if len(clean) == 1:
        return [50] * n

    if len(clean) >= n:
        idxs = [int(round(i * (len(clean) - 1) / (n - 1))) for i in range(n)]
        sampled = [clean[idx] for idx in idxs]
    else:
        sampled = clean + [clean[-1]] * (n - len(clean))

    lo, hi = min(sampled), max(sampled)
    span = hi - lo
    if span <= 1e-9:
        return [50] * n
    return [max(8, min(95, int(round(8 + (v - lo) * 87.0 / span)))) for v in sampled]


def _wmo_to_code_and_text(wmo: int) -> Tuple[int, str]:
    """WMO 天气代码 -> (归一化枚举 0..6, 简洁英文描述)。"""
    if wmo == 0:
        return 0, "Clear"
    if wmo in (1, 2):
        return 1, "Partly Cloudy"
    if wmo == 3:
        return 2, "Cloudy"
    if wmo in (45, 48):
        return 6, "Fog"
    if wmo in (51, 53, 55, 56, 57):
        return 3, "Drizzle"
    if wmo in (61, 63, 65, 66, 67, 80, 81, 82):
        return 3, "Rain"
    if wmo in (71, 73, 75, 77, 85, 86):
        return 5, "Snow"
    if wmo in (95, 96, 99):
        return 4, "Storm"
    return 1, "Fair"


@dataclass
class WeatherSnapshot:
    valid: bool = False
    weather_code: int = 0
    temp_c: int = 0
    feels_c: int = 0
    temp_min_c: int = 0
    temp_max_c: int = 0
    humidity: int = 0
    wind_kmh: int = 0
    city: str = "Local"
    cond: str = "Loading..."


class WeatherFeed:
    """后台异步天气采集器（每 600 秒更新，不阻塞主循环）。"""

    def __init__(self, city_override: Optional[str] = None, interval_sec: float = 600.0) -> None:
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._city_override = city_override
        self._interval = max(60.0, interval_sec)
        self._snap = WeatherSnapshot()
        self._lat = 30.67
        self._lon = 104.07
        self._city = city_override or "Chengdu"
        threading.Thread(target=self._worker, daemon=True, name="weather-feed").start()

    def _detect_location(self) -> None:
        if self._city_override:
            self._city = self._city_override
            return
        try:
            data = _http_get_json("http://ip-api.com/json/?fields=city,lat,lon", timeout=5.0)
            if data.get("lat") is not None and data.get("lon") is not None:
                self._lat = float(data["lat"])
                self._lon = float(data["lon"])
            if data.get("city"):
                self._city = str(data["city"]).strip()[:16]
        except Exception:
            pass

    def _fetch_open_meteo(self) -> Optional[WeatherSnapshot]:
        url = (
            f"https://api.open-meteo.com/v1/forecast?"
            f"latitude={self._lat:.4f}&longitude={self._lon:.4f}"
            f"&current=temperature_2m,relative_humidity_2m,apparent_temperature,weather_code,wind_speed_10m"
            f"&daily=temperature_2m_max,temperature_2m_min&timezone=auto&forecast_days=1"
        )
        data = _http_get_json(url, timeout=6.0)
        cur = data.get("current") or {}
        daily = data.get("daily") or {}
        wmo = int(cur.get("weather_code", 0))
        code, cond = _wmo_to_code_and_text(wmo)
        tmax_list = daily.get("temperature_2m_max") or [cur.get("temperature_2m", 0)]
        tmin_list = daily.get("temperature_2m_min") or [cur.get("temperature_2m", 0)]
        return WeatherSnapshot(
            valid=True,
            weather_code=code,
            temp_c=int(round(float(cur.get("temperature_2m", 0)))),
            feels_c=int(round(float(cur.get("apparent_temperature", cur.get("temperature_2m", 0))))),
            temp_min_c=int(round(float(tmin_list[0]))),
            temp_max_c=int(round(float(tmax_list[0]))),
            humidity=max(0, min(100, int(round(float(cur.get("relative_humidity_2m", 0)))))),
            wind_kmh=max(0, min(255, int(round(float(cur.get("wind_speed_10m", 0)))))),
            city=self._city,
            cond=cond,
        )

    def _fetch_wttr(self) -> Optional[WeatherSnapshot]:
        loc = f"{self._lat:.2f},{self._lon:.2f}"
        data = _http_get_json(f"https://wttr.in/{loc}?format=j1", timeout=7.0)
        cc = (data.get("current_condition") or [{}])[0]
        day0 = (data.get("weather") or [{}])[0]
        desc = ((cc.get("weatherDesc") or [{}])[0].get("value") or "Fair").strip()
        low = desc.lower()
        if "thunder" in low or "storm" in low:
            code = 4
        elif "snow" in low or "sleet" in low:
            code = 5
        elif "rain" in low or "drizzle" in low or "shower" in low:
            code = 3
        elif "fog" in low or "mist" in low or "haze" in low:
            code = 6
        elif "overcast" in low or "cloudy" in low:
            code = 1 if "partly" in low else 2
        else:
            code = 0
        return WeatherSnapshot(
            valid=True,
            weather_code=code,
            temp_c=int(round(float(cc.get("temp_C", 0)))),
            feels_c=int(round(float(cc.get("FeelsLikeC", cc.get("temp_C", 0))))),
            temp_min_c=int(round(float(day0.get("mintempC", cc.get("temp_C", 0))))),
            temp_max_c=int(round(float(day0.get("maxtempC", cc.get("temp_C", 0))))),
            humidity=max(0, min(100, int(round(float(cc.get("humidity", 0)))))),
            wind_kmh=max(0, min(255, int(round(float(cc.get("windspeedKmph", 0)))))),
            city=self._city,
            cond=desc[:16],
        )

    def _worker(self) -> None:
        self._detect_location()
        while not self._stop.is_set():
            snap = None
            try:
                snap = self._fetch_wttr()
            except Exception:
                try:
                    snap = self._fetch_open_meteo()
                except Exception:
                    snap = None
            if snap is not None:
                with self._lock:
                    self._snap = snap
            self._stop.wait(self._interval)

    def get_snapshot(self) -> WeatherSnapshot:
        with self._lock:
            return WeatherSnapshot(**self._snap.__dict__)

    def close(self) -> None:
        self._stop.set()


@dataclass
class MarketItem:
    symbol: str
    price_str: str = "--"
    chg_pct_x100: int = 0
    valid: bool = False
    spark: List[int] = field(default_factory=lambda: [50] * 10)


class MarketFeed:
    """后台异步 6 标的金融行情采集器（A50 / QQQ / DJI / BTC / ETH / USDCNY）。"""

    SYMBOLS = ("A50", "QQQ", "DJI", "BTC", "ETH", "USDCNY")

    def __init__(self, interval_sec: float = 300.0) -> None:
        self._lock = threading.Lock()
        self._stop = threading.Event()
        self._interval = max(30.0, interval_sec)
        self._items: dict[str, MarketItem] = {sym: MarketItem(symbol=sym) for sym in self.SYMBOLS}
        self._items_1y: dict[str, MarketItem] = {sym: MarketItem(symbol=sym) for sym in self.SYMBOLS}
        self._a50_hist: List[float] = []
        self._last_1y_poll = 0.0
        threading.Thread(target=self._worker, daemon=True, name="market-feed").start()

    def _fetch_a50(self) -> Optional[MarketItem]:
        # 优先新浪财经富时中国 A50 实时期货接口（稳定、零断连）
        try:
            req = urllib.request.Request(
                "https://hq.sinajs.cn/list=hf_CHA50CFD",
                headers={"Referer": "https://finance.sina.com.cn", "User-Agent": UA_HEADER["User-Agent"]},
            )
            with urllib.request.urlopen(req, timeout=5.0) as resp:
                txt = resp.read().decode("gbk", errors="replace")
            if '"' in txt:
                body = txt.split('"', 2)[1]
                parts = body.split(",")
                if len(parts) >= 9 and parts[0]:
                    price = float(parts[0])
                    high_p = float(parts[4]) if parts[4] else price
                    low_p = float(parts[5]) if parts[5] else price
                    prev_settle = float(parts[7]) if parts[7] else price
                    open_p = float(parts[8]) if parts[8] else prev_settle
                    chg_pct = ((price - prev_settle) / prev_settle * 100.0) if prev_settle else 0.0

                    self._a50_hist.append(price)
                    if len(self._a50_hist) > 20:
                        self._a50_hist.pop(0)
                    spark_vals = (
                        [prev_settle, open_p, low_p, high_p, price]
                        if len(self._a50_hist) < 3
                        else list(self._a50_hist)
                    )
                    return MarketItem(
                        symbol="A50",
                        price_str=f"{price:.1f}",
                        chg_pct_x100=int(round(chg_pct * 100.0)),
                        valid=True,
                        spark=_resample_spark(spark_vals, 10),
                    )
        except Exception:
            pass

        # 备用降级：东方财富 A50 当月连续
        data = _http_get_json(
            "https://push2.eastmoney.com/api/qt/stock/get?secid=104.CN00Y&fields=f43,f170,f60",
            timeout=5.0,
        )
        d = data.get("data") or {}
        raw_p = d.get("f43")
        raw_chg = d.get("f170")
        if raw_p is None or raw_p == "-":
            return None
        price = float(raw_p) / 10.0
        chg_x100 = int(raw_chg) if (raw_chg is not None and raw_chg != "-") else 0
        self._a50_hist.append(price)
        if len(self._a50_hist) > 20:
            self._a50_hist.pop(0)
        return MarketItem(
            symbol="A50",
            price_str=f"{price:.1f}",
            chg_pct_x100=chg_x100,
            valid=True,
            spark=_resample_spark(list(self._a50_hist), 10),
        )

    def _fetch_yahoo(self, sym: str, ticker: str, decimals: int) -> Optional[MarketItem]:
        url = f"https://query1.finance.yahoo.com/v8/finance/chart/{ticker}?range=1d&interval=15m"
        data = _http_get_json(url, timeout=6.0)
        res = ((data.get("chart") or {}).get("result") or [None])[0]
        if not res:
            return None
        meta = res.get("meta") or {}
        price = meta.get("regularMarketPrice")
        prev = meta.get("chartPreviousClose") or meta.get("previousClose")
        if price is None:
            return None
        price = float(price)
        chg_pct = ((price - float(prev)) / float(prev) * 100.0) if prev else 0.0

        quotes = ((res.get("indicators") or {}).get("quote") or [{}])[0]
        closes = quotes.get("close") or []
        spark = _resample_spark([c for c in closes if c is not None], 10)

        pstr = f"{price:.{decimals}f}" if decimals > 0 else f"{int(round(price))}"
        return MarketItem(
            symbol=sym,
            price_str=pstr,
            chg_pct_x100=int(round(chg_pct * 100.0)),
            valid=True,
            spark=spark,
        )

    def _fetch_crypto(self, sym: str, binance_pair: str, okx_pair: str, decimals: int) -> Optional[MarketItem]:
        # 优先 Binance，失败自动降级 OKX
        try:
            tk = _http_get_json(f"https://api.binance.com/api/v3/ticker/24hr?symbol={binance_pair}", timeout=5.0)
            price = float(tk["lastPrice"])
            chg_pct = float(tk["priceChangePercent"])
            spark_vals: List[float] = []
            try:
                kl = _http_get_json(
                    f"https://api.binance.com/api/v3/klines?symbol={binance_pair}&interval=1h&limit=12",
                    timeout=5.0,
                )
                spark_vals = [float(k[4]) for k in kl if len(k) >= 5]
            except Exception:
                pass
            pstr = f"{price:.{decimals}f}" if decimals > 0 else f"{int(round(price))}"
            return MarketItem(
                symbol=sym,
                price_str=pstr,
                chg_pct_x100=int(round(chg_pct * 100.0)),
                valid=True,
                spark=_resample_spark(spark_vals or [price], 10),
            )
        except Exception:
            pass

        try:
            tk = _http_get_json(f"https://www.okx.com/api/v5/market/ticker?instId={okx_pair}", timeout=5.0)
            row = (tk.get("data") or [{}])[0]
            price = float(row["last"])
            open24 = float(row.get("open24h") or price)
            chg_pct = ((price - open24) / open24 * 100.0) if open24 else 0.0
            pstr = f"{price:.{decimals}f}" if decimals > 0 else f"{int(round(price))}"
            return MarketItem(
                symbol=sym,
                price_str=pstr,
                chg_pct_x100=int(round(chg_pct * 100.0)),
                valid=True,
                spark=[50] * 10,
            )
        except Exception:
            return None

    def _fetch_a50_1y(self) -> Optional[MarketItem]:
        # 优先新浪财经富时中国 A50 全球期货日 K（取近 252 个交易日 ≈ 1 年）
        try:
            req = urllib.request.Request(
                "https://stock2.finance.sina.com.cn/futures/api/jsonp.php/var=/GlobalFuturesService.getGlobalFuturesDailyKLine?symbol=CHA50CFD",
                headers={"Referer": "https://finance.sina.com.cn", "User-Agent": UA_HEADER["User-Agent"]},
            )
            with urllib.request.urlopen(req, timeout=8.0) as resp:
                txt = resp.read().decode("utf-8", errors="replace")
            lb = txt.find("[")
            rb = txt.rfind("]")
            if lb != -1 and rb > lb:
                rows = json.loads(txt[lb : rb + 1])
                closes = [float(r["close"]) for r in rows[-252:] if r.get("close") is not None and float(r["close"]) > 0]
                if len(closes) >= 2:
                    price = closes[-1]
                    base = closes[0]
                    chg_pct = ((price - base) / base * 100.0) if base else 0.0
                    return MarketItem(
                        symbol="A50",
                        price_str=f"{price:.1f}",
                        chg_pct_x100=int(round(chg_pct * 100.0)),
                        valid=True,
                        spark=_resample_spark(closes, 10),
                    )
        except Exception:
            pass

        # 备用降级：东方财富 A50 当月连续周 K（52 周 ≈ 1 年）
        try:
            data = _http_get_json(
                "https://push2his.eastmoney.com/api/qt/stock/kline/get?"
                "secid=104.CN00Y&fields1=f1,f2,f3,f4,f5,f6"
                "&fields2=f51,f52,f53,f54,f55,f56&klt=102&fqt=0&lmt=52&end=20500101",
                timeout=6.0,
            )
            klines = ((data.get("data") or {}).get("klines")) or []
            closes = []
            for row in klines:
                parts = str(row).split(",")
                if len(parts) >= 3:
                    closes.append(float(parts[2]))
            if len(closes) >= 2:
                price = closes[-1]
                base = closes[0]
                chg_pct = ((price - base) / base * 100.0) if base else 0.0
                return MarketItem(
                    symbol="A50",
                    price_str=f"{price:.1f}",
                    chg_pct_x100=int(round(chg_pct * 100.0)),
                    valid=True,
                    spark=_resample_spark(closes, 10),
                )
        except Exception:
            pass
        return None

    def _fetch_yahoo_1y(self, sym: str, ticker: str, decimals: int) -> Optional[MarketItem]:
        url = f"https://query1.finance.yahoo.com/v8/finance/chart/{ticker}?range=1y&interval=1wk"
        data = _http_get_json(url, timeout=6.0)
        res = ((data.get("chart") or {}).get("result") or [None])[0]
        if not res:
            return None
        meta = res.get("meta") or {}
        quotes = ((res.get("indicators") or {}).get("quote") or [{}])[0]
        closes = [float(c) for c in (quotes.get("close") or []) if c is not None and float(c) > 0]
        if len(closes) < 2:
            return None
        price = float(meta.get("regularMarketPrice") or closes[-1])
        base = closes[0]
        chg_pct = ((price - base) / base * 100.0) if base else 0.0
        pstr = f"{price:.{decimals}f}" if decimals > 0 else f"{int(round(price))}"
        return MarketItem(
            symbol=sym,
            price_str=pstr,
            chg_pct_x100=int(round(chg_pct * 100.0)),
            valid=True,
            spark=_resample_spark(closes, 10),
        )

    def _fetch_crypto_1y(self, sym: str, binance_pair: str, okx_pair: str, decimals: int) -> Optional[MarketItem]:
        try:
            kl = _http_get_json(
                f"https://api.binance.com/api/v3/klines?symbol={binance_pair}&interval=1w&limit=52",
                timeout=6.0,
            )
            closes = [float(k[4]) for k in kl if len(k) >= 5 and float(k[4]) > 0]
            if len(closes) >= 2:
                price = closes[-1]
                base = closes[0]
                chg_pct = ((price - base) / base * 100.0) if base else 0.0
                pstr = f"{price:.{decimals}f}" if decimals > 0 else f"{int(round(price))}"
                return MarketItem(
                    symbol=sym,
                    price_str=pstr,
                    chg_pct_x100=int(round(chg_pct * 100.0)),
                    valid=True,
                    spark=_resample_spark(closes, 10),
                )
        except Exception:
            pass

        try:
            res = _http_get_json(
                f"https://www.okx.com/api/v5/market/candles?instId={okx_pair}&bar=1W&limit=52",
                timeout=6.0,
            )
            rows = list(reversed(res.get("data") or []))
            closes = [float(r[4]) for r in rows if len(r) >= 5 and float(r[4]) > 0]
            if len(closes) >= 2:
                price = closes[-1]
                base = closes[0]
                chg_pct = ((price - base) / base * 100.0) if base else 0.0
                pstr = f"{price:.{decimals}f}" if decimals > 0 else f"{int(round(price))}"
                return MarketItem(
                    symbol=sym,
                    price_str=pstr,
                    chg_pct_x100=int(round(chg_pct * 100.0)),
                    valid=True,
                    spark=_resample_spark(closes, 10),
                )
        except Exception:
            pass
        return None

    def _poll_1y_once(self) -> None:
        fetchers = [
            ("A50", lambda: self._fetch_a50_1y()),
            ("QQQ", lambda: self._fetch_yahoo_1y("QQQ", "QQQ", 2)),
            ("DJI", lambda: self._fetch_yahoo_1y("DJI", "%5EDJI", 0)),
            ("BTC", lambda: self._fetch_crypto_1y("BTC", "BTCUSDT", "BTC-USDT", 0)),
            ("ETH", lambda: self._fetch_crypto_1y("ETH", "ETHUSDT", "ETH-USDT", 1)),
            ("USDCNY", lambda: self._fetch_yahoo_1y("USDCNY", "CNY=X", 4)),
        ]
        with ThreadPoolExecutor(max_workers=6) as pool:
            futs = [(sym, pool.submit(fn)) for sym, fn in fetchers]
            for sym, fut in futs:
                if self._stop.is_set():
                    break
                try:
                    item = fut.result(timeout=8.0)
                    if item is not None:
                        with self._lock:
                            self._items_1y[sym] = item
                except Exception:
                    continue

    def _poll_once(self) -> None:
        fetchers = [
            ("A50", lambda: self._fetch_a50()),
            ("QQQ", lambda: self._fetch_yahoo("QQQ", "QQQ", 2)),
            ("DJI", lambda: self._fetch_yahoo("DJI", "%5EDJI", 0)),
            ("BTC", lambda: self._fetch_crypto("BTC", "BTCUSDT", "BTC-USDT", 0)),
            ("ETH", lambda: self._fetch_crypto("ETH", "ETHUSDT", "ETH-USDT", 1)),
            ("USDCNY", lambda: self._fetch_yahoo("USDCNY", "CNY=X", 4)),
        ]
        with ThreadPoolExecutor(max_workers=6) as pool:
            futs = [(sym, pool.submit(fn)) for sym, fn in fetchers]
            for sym, fut in futs:
                if self._stop.is_set():
                    break
                try:
                    item = fut.result(timeout=8.0)
                    if item is not None:
                        with self._lock:
                            self._items[sym] = item
                except Exception:
                    continue

        now_m = time.monotonic()
        with self._lock:
            has_missing_1y = any(not it.valid for it in self._items_1y.values())
        retry_gap = 60.0 if has_missing_1y else 1800.0
        if self._last_1y_poll == 0.0 or (now_m - self._last_1y_poll >= retry_gap):
            self._poll_1y_once()
            self._last_1y_poll = now_m

    def _worker(self) -> None:
        while not self._stop.is_set():
            self._poll_once()
            self._stop.wait(self._interval)

    def get_snapshot(self) -> List[tuple[str, str, int, bool, List[int]]]:
        with self._lock:
            out = []
            for sym in self.SYMBOLS:
                it = self._items[sym]
                out.append((it.symbol, it.price_str, it.chg_pct_x100, it.valid, list(it.spark)))
            return out

    def get_snapshot_1y(self) -> List[tuple[str, str, int, bool, List[int]]]:
        with self._lock:
            out = []
            for sym in self.SYMBOLS:
                it = self._items_1y[sym]
                out.append((it.symbol, it.price_str, it.chg_pct_x100, it.valid, list(it.spark)))
            return out

    def close(self) -> None:
        self._stop.set()
