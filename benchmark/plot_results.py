# plot_results.py
from pathlib import Path
from statistics import mean
import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt

ROOT = Path(__file__).resolve().parent.parent
INPUT = ROOT / "evidence"
OUTPUT = ROOT / "docs" / "assets"
OUTPUT.mkdir(parents=True, exist_ok=True)

FILES = {
    "16 ms\nSkewed · Cap 2": "arrival_16ms.txt",
    "32 ms\nUniform · Cap 2": "arrival_32ms_uniform_capacity2.txt",
    "32 ms\nUniform · Cap 8": "arrival_32ms_uniform_capacity8.txt",
}

STRATEGIES = {
    "random": ("Random", "#94A3B8"),
    "round_robin": ("Round Robin", "#60A5FA"),
    "least_loaded": ("Least Loaded", "#F59E0B"),
    "cache_slo_adaptive": ("CachePilot Adaptive", "#059669"),
}


def load_results(filename):
    rows = {key: [] for key in STRATEGIES}
    for line in (INPUT / filename).read_text(encoding="utf-8").splitlines():
        fields = line.split()
        if fields and fields[0] in rows:
            rows[fields[0]].append(
                [float(v.rstrip("%")) for v in fields[2:7]]
            )

    for key, values in rows.items():
        if len(values) != 5 or any(len(row) != 5 for row in values):
            raise ValueError(f"Invalid benchmark data: {filename}, {key}")

    return {key: list(map(mean, zip(*values))) for key, values in rows.items()}


data = [load_results(filename) for filename in FILES.values()]


def plot(metrics, filename, latency=False):
    fig, axes = plt.subplots(2, 1, figsize=(12, 8.5))
    width = 0.2

    for ax, (column, title) in zip(axes, metrics):
        for i, (key, (label, color)) in enumerate(STRATEGIES.items()):
            x = [j + (i - 1.5) * width for j in range(len(data))]
            values = [scenario[key][column] for scenario in data]
            bars = ax.bar(x, values, width * 0.92, label=label, color=color)

            ax.bar_label(
                bars,
                labels=[f"{v:.1f}" if latency else f"{v:.2f}%" for v in values],
                padding=3,
                fontsize=9,
                fontweight="bold" if i == 3 else "normal",
            )

        ax.set_title(title, fontsize=14, fontweight="bold", loc="left", pad=12)
        ax.set_xticks(range(len(FILES)), FILES.keys())
        ax.set_ylabel("Latency (ms)" if latency else "Percentage (%)")
        ax.set_axisbelow(True)
        ax.grid(axis="y", linestyle="--", alpha=0.3)
        ax.spines[["top", "right", "left"]].set_visible(False)
        ax.tick_params(axis="both", length=0, pad=7)

        if latency:
            ax.set_yscale("log")
            ax.set_ylim(30, 20000)
            ax.set_yticks(
                [50, 100, 200, 500, 1000, 2000, 5000, 10000],
                ["50", "100", "200", "500", "1k", "2k", "5k", "10k"],
            )
            ax.axhline(180, color="#DC2626", linestyle="--", linewidth=1.2)
            ax.text(0.99, 180, "SLO 180 ms", transform=ax.get_yaxis_transform(),
                    ha="right", va="bottom", color="#DC2626", fontsize=9)
        else:
            ax.set_ylim(0, 115)
            ax.set_yticks(range(0, 101, 20))

    handles, labels = axes[0].get_legend_handles_labels()
    fig.legend(handles, labels, loc="upper center", ncol=4,
               frameon=False, fontsize=11, bbox_to_anchor=(0.5, 0.995))

    fig.text(
        0.5, 0.015,
        "Discrete-event simulation  |  4 nodes  |  500 requests per run  |  "
        "Mean of 5 seeds (2026–2030)" + ("  |  Log scale" if latency else ""),
        ha="center", fontsize=10, color="#64748B",
    )

    fig.tight_layout(rect=[0.02, 0.045, 0.98, 0.94], h_pad=2.5)
    fig.savefig(OUTPUT / filename, dpi=200, bbox_inches="tight", facecolor="white")
    plt.close(fig)
    print(f"Generated: {OUTPUT / filename}")


if __name__ == "__main__":
    plot(
        [(0, "Average TTFT — Lower is better"),
         (1, "P95 TTFT — Lower is better")],
        "latency_comparison.png",
        latency=True,
    )

    plot(
        [(4, "Cache Hit Rate — Higher is better"),
         (3, "SLO Violation Rate — Lower is better")],
        "cache_slo_comparison.png",
    )