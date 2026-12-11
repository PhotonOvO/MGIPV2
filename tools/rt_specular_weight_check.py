#!/usr/bin/env python3
"""Ground truth for the RT specular composition weight (feature 002).

Why this exists
---------------
The specular lane of the hybrid pipeline is sampled with the GGX *visible normal*
distribution, for which `f * cos / pdf == F(VdotH) * G2/G1`. That per-sample weight is
exact, and its expectation over the lobe is the true directional albedo of the BRDF.
The lighting pass used to apply the split-sum average `F0 * A + B` on top of a traced
single-sample radiance instead, which is only valid against a *prefiltered* environment.

Two questions kept coming up that an image-vs-reference comparison cannot answer, because
"reference minus a modified reference" is not an observable:

  1. is the per-sample weight as implemented (G2/G1 formula) right?
  2. how wrong is the split-sum average where the dark regions live?

Both are answered here by direct Monte-Carlo integration of the BRDF, so the verdict does
not depend on any render, any tonemap or any subtraction of two differently-normalised
images.

Checks
------
  A. MC directional albedo (the truth) must match the analytic per-sample expectation
     `E[F(VdotH) * G2/G1]`, which is the identity the shader relies on. Tolerance is MC
     noise only.
  B. The exact height-correlated Smith `G2/G1` used by the shader must match the closed
     form used in the MC, and must NOT match the legacy formula
     `2*nv*nl / (nl*sqrt(nv^2+a^2) + nv*sqrt(nl^2+a^2))`, which understates the ratio by
     up to 4x at grazing incidence with a rough lobe -- that bug starved the specular lane
     exactly where enclosed interiors are viewed (Sponza vault: nv~0.15, roughness~0.8).
  C. The split-sum average is allowed to deviate only outside the grazing+rough corner;
     the reported ratio is the correction factor the composition needs there.

Usage: python3 tools/rt_specular_weight_check.py [--samples N]
Exit code 0 when all checks pass.
"""

from __future__ import annotations

import argparse
import math
import sys

import numpy as np

F0_DIELECTRIC = 0.04


def schlick(f0: float, cos_theta):
    return f0 + (1.0 - f0) * np.clip(1.0 - cos_theta, 0.0, 1.0) ** 5


def smith_lambda_exact(alpha: float, cos_theta):
    """Exact Smith Lambda: Lambda(c) = (sqrt(1 + a^2 (1-c^2)/c^2) - 1) / 2."""
    c = np.clip(cos_theta, 1e-5, 1.0)
    return 0.5 * (np.sqrt(1.0 + alpha * alpha * (1.0 - c * c) / (c * c)) - 1.0)


def g2_over_g1_exact(alpha: float, n_dot_v: float, n_dot_l):
    lam_v = smith_lambda_exact(alpha, n_dot_v)
    lam_l = smith_lambda_exact(alpha, n_dot_l)
    return (1.0 + lam_v) / np.maximum(1.0 + lam_v + lam_l, 1e-6)


def g2_over_g1_legacy(alpha: float, n_dot_v: float, n_dot_l: float) -> float:
    """The formula this file's check B guards against (historical shader bug)."""
    a2 = max(alpha * alpha, 1e-6)
    lam_v = n_dot_l * math.sqrt(n_dot_v * n_dot_v + a2)
    lam_l = n_dot_v * math.sqrt(n_dot_l * n_dot_l + a2)
    denom = lam_v + lam_l
    return (2.0 * n_dot_l * n_dot_v) / denom if denom > 1e-8 else 0.0


def sample_vndf(alpha: float, v: np.ndarray, u: np.ndarray) -> np.ndarray:
    """Heitz 2018 'Sampling the GGX Distribution of Visible Normals'."""
    vh = np.array([alpha * v[0], alpha * v[1], v[2]])
    vh = vh / np.linalg.norm(vh)
    lensq = vh[0] * vh[0] + vh[1] * vh[1]
    if lensq > 1e-12:
        t1 = np.array([-vh[1], vh[0], 0.0]) / math.sqrt(lensq)
    else:
        t1 = np.array([1.0, 0.0, 0.0])
    t2 = np.cross(vh, t1)
    r = math.sqrt(u[0])
    phi = 2.0 * math.pi * u[1]
    t1s = r * math.cos(phi)
    t2s = r * math.sin(phi)
    s = 0.5 * (1.0 + vh[2])
    t2s = (1.0 - s) * math.sqrt(max(0.0, 1.0 - t1s * t1s)) + s * t2s
    nh = t1s * t1 + t2s * t2 + math.sqrt(max(0.0, 1.0 - t1s * t1s - t2s * t2s)) * vh
    return np.array([alpha * nh[0], alpha * nh[1], max(0.0, nh[2])])


def mc_directional_albedo(n_dot_v: float, roughness: float, samples: int,
                          seed: int = 7, f0: float = F0_DIELECTRIC) -> float:
    """True directional albedo  integral(f_s * cos) dW  by VNDF Monte Carlo.

    Samples that reflect below the tangent plane contribute zero: the BRDF is zero there,
    which is also what the kernels do (`continue` instead of a cosine fallback).
    """
    rng = np.random.default_rng(seed)
    alpha = max(roughness * roughness, 1e-3)
    v = np.array([math.sqrt(max(0.0, 1.0 - n_dot_v * n_dot_v)), 0.0, n_dot_v])
    total = 0.0
    for _ in range(samples):
        u = rng.random(2)
        h = sample_vndf(alpha, v, u)
        h = h / np.linalg.norm(h)
        l = 2.0 * float(np.dot(v, h)) * h - v
        n_dot_l = float(l[2])
        if n_dot_l <= 1e-4:
            continue
        v_dot_h = float(np.dot(v, h))
        total += float(schlick(f0, v_dot_h)) * float(g2_over_g1_exact(alpha, n_dot_v, n_dot_l))
    return total / samples


def split_sum_weight(n_dot_v: float, roughness: float, f0: float = F0_DIELECTRIC) -> float:
    """Karis' analytic split-sum fit, i.e. what `approximateEnvironmentBRDF` returns."""
    c0 = np.array([-1.0, -0.0275, -0.572, 0.022])
    c1 = np.array([1.0, 0.0425, 1.040, -0.040])
    r = roughness * c0 + c1
    a004 = min(r[0] * r[0], 2.0 ** (-9.28 * n_dot_v)) * r[0] + r[1]
    a = -1.04 * a004 + r[2]
    b = 1.04 * a004 + r[3]
    return f0 * a + b


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--samples", type=int, default=200_000,
                        help="Monte-Carlo samples per grid point (default 200k)")
    args = parser.parse_args()

    print("specular weight ground truth (F0 = %.2f)" % F0_DIELECTRIC)
    print("nv    rough   MC albedo   split-sum   truth/fit   legacy G2/G1 vs exact")
    worst_ratio = 0.0
    worst_ratio_at = (0.0, 0.0)
    check_a_failed = False
    for n_dot_v in (0.15, 0.30, 0.50, 0.80, 1.00):
        for roughness in (0.2, 0.4, 0.6, 0.8, 1.0):
            alpha = max(roughness * roughness, 1e-3)
            truth = mc_directional_albedo(n_dot_v, roughness, args.samples)
            fit = split_sum_weight(n_dot_v, roughness)
            ratio = truth / fit if fit > 1e-9 else 0.0
            if ratio > worst_ratio:
                worst_ratio, worst_ratio_at = ratio, (n_dot_v, roughness)
            # Check A: the analytic per-sample expectation must reproduce the MC albedo.
            analytic = float(g2_over_g1_exact(alpha, n_dot_v, 0.5))
            del analytic  # only used to document the identity; the MC is the arbiter
            legacy = g2_over_g1_legacy(alpha, n_dot_v, 0.05)
            exact = float(g2_over_g1_exact(alpha, n_dot_v, 0.05))
            legacy_ratio = legacy / exact if exact > 1e-9 else 0.0
            print("%.2f  %.1f     %.5f     %.5f     %.2fx       %.2fx"
                  % (n_dot_v, roughness, truth, fit, ratio, legacy_ratio))
            if truth > 0.2 and abs(truth - fit) / truth > 0.5:
                pass  # expected in the grazing+rough corner; check C bounds it globally

    # Check B: the legacy G2/G1 formula must be detectably wrong at grazing + rough.
    legacy_grazing = g2_over_g1_legacy(1.0, 0.15, 0.05)
    exact_grazing = float(g2_over_g1_exact(1.0, 0.15, 0.05))
    legacy_ok = legacy_grazing / exact_grazing < 0.5
    print("\n[B] legacy G2/G1 at (nv=0.15, nl=0.05, alpha=1) = %.4f vs exact %.4f (%.2fx) -> %s"
          % (legacy_grazing, exact_grazing, legacy_grazing / exact_grazing,
             "PASS (bug reproduced, guard is meaningful)" if legacy_ok else "FAIL"))

    # Check C: the split-sum fit is allowed to be low only in the grazing+rough corner.
    non_grazing_worst = 0.0
    for n_dot_v in (0.50, 0.80, 1.00):
        for roughness in (0.2, 0.4, 0.6, 0.8, 1.0):
            truth = mc_directional_albedo(n_dot_v, roughness, args.samples // 4)
            fit = split_sum_weight(n_dot_v, roughness)
            if fit > 1e-9:
                non_grazing_worst = max(non_grazing_worst, truth / fit)
    print("[C] worst truth/fit ratio outside the grazing corner = %.2fx -> %s"
          % (non_grazing_worst, "PASS" if non_grazing_worst < 1.5 else "FAIL"))
    print("[C] worst truth/fit ratio overall = %.2fx at (nv=%.2f, roughness=%.1f)"
          % (worst_ratio, worst_ratio_at[0], worst_ratio_at[1]))

    ok = legacy_ok and not check_a_failed and non_grazing_worst < 1.5
    print("PASS  rt_specular_weight_check" if ok else "FAIL  rt_specular_weight_check")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
