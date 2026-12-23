// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <initializer_list>
#include <string_view>

/// Checks the signatures on release manifests (docs/devel/RELEASE_SIGNING.md).
///
/// A manifest is accepted only when three signatures verify, each by a key the channel trusts:
/// the minisign `.minisig` (Ed25519) and the two lines of its `.pqsig`, ML-DSA-87 and
/// SLH-DSA-SHAKE-128f. A forger has to break elliptic curves, lattices and SHAKE-256 at once.
///
/// Only prehashed minisign signatures (`minisign -S -H`, algorithm "ED": Ed25519 over the
/// BLAKE2b-512 of the file) are accepted; a legacy signature over the raw file is refused, as the
/// release workflow and the easy installer refuse it. The trusted comment's global signature is
/// checked too, so a comment cannot be swapped onto someone else's signature. Both `.pqsig`
/// signatures cover the SHA-512 of the file followed by the trusted comment, which must be the
/// `.minisig`'s comment exactly.
namespace helix::release_signature {

/// The base64 key line of `.github/release-minisign.pub`, the public half of the offline
/// release key the release workflow signs every channel manifest with. A test pins the two
/// equal.
inline constexpr std::string_view kReleasePublicKey =
    "RWRXImmr5YYfqd5aaV48WN+50k5e83NgKuEtxECC6agLUBkXG7t7AH9S";

/// The dev-channel key: alpha releases are signed with it so they publish without a
/// reviewer. Trusted on the dev channel only, never on stable or beta. A test pins it equal
/// to `.github/release-minisign-dev.pub`.
inline constexpr std::string_view kDevPublicKey =
    "RWQ5WGSrpMb3A20ZeKsMXemkvV0Cbbhtf2H+IecKhyrn/ln5w3zhM0tv";

/// The text of `.github/release-pq.pub`: the release key's post-quantum halves, one key line per
/// algorithm (ML-DSA-87, SLH-DSA-SHAKE-128f). A test pins the two equal.
inline constexpr std::string_view kReleasePqKeys =
    "untrusted comment: helixscreen main release post-quantum public keys\n"
    "TThrbrvKMXVYiJhrE1ipxH7+"
    "jR8jtMecqlT3FpnqxUt1itjx7fyEpyzNKnzXOnvEzd4FG2Os4IwwQf0g3Ljorwgxi4rnO3It4hbUUhC6gMAded9Y+"
    "9JbUzOvSwHIKJXTq70awHHVQMTQX1EYTmneFFVAZUgDBW8eugbCKdeDANIbLkGnN7o88kkFlxMLMRG/"
    "2IAEzYx6DWSHvVweOyl6AVqMdCDH7fRAfA2tjnHdnpg0P9QjYHJtkWVJYG2OzhvKywgzi63gkmVTdc7F7a94zFK0nZFayQ"
    "SPGK5VKebRksx04hTbgT2UKHTzP9kPDgVkK2fLZhYZZ59xZtsRe0gl6WprEe0aBygNuvk0UFm122Oi+WairzPUwc+"
    "RGVmBUADnAC0dz4FaKKVeNUshvsdIbTzbAgpgX/W3IfsXyceqvOzWVPunw/"
    "JiEMAHqjBENmtD4IQRyzTzoYsXllwtAmsUjCh9jskLwTN9hw4h4i0zzPBIeENfZXAIs0WtwdmTeAt/qaXHe+a6U/"
    "Y8lRL3aLI33DC+Fo0lNcGksKA9c4f6QV16ceynBjdmBEOQHt49SR5dW2RXE3rBqnJ8VFGDsrmtJ9rjWeN4IqFvge0C7+"
    "cgZhWUGeTjxW3MCf5oPOiSWiDGz74pQQJ7Y5md3dgaGEaw9dHm3lpXMwi9nmTaJaX1B+"
    "2KMNuizebsLYxvLUWBlSHU69PD8mBgMjUajou7CCd02OjscS6hHtSCDLk/"
    "YeAfxqCsMeIHGHLArJPV2A2PXo0cgTZgt+KpXBw7nKkzLbRSx5Bg5eA02LO549Ca6Yey9V3tUmc9XpTS9X5eKsfi+"
    "KAJIwhiwgl5p+R7NHdd8NU+k+yCiB/m1pQxfGhKk2WkDgfVpmzgIbSSHRa/"
    "PhRKBLr+"
    "112Xx3fdtho10DnZYXo20mTL5R1vZdHMHHksZVbladuGEM1huKGGyl2dROVcgGb18jDG6uaGcRqazld6KQoXJc9pvYkpBj"
    "2yDf4M9x+zTFUQUcF46vB5VxlyYUFb7rhb+2ocQ/ZsuD2MZR66DBzl7Xeobf95wJqBdZSY4qgszSz8EEzN23Aon9e4n/"
    "Ry78ixm7fFyV4miPoNqT9jPPkVDjyyIhQPq/sYsEDv6CGN2fFtEaZz3/"
    "s6WX0rv6Y8PJppu5mmHhLxl8Yl9kkw6X8PuhWNAVUL6YmH/"
    "WAdwQre88Y94SH6HmS2XOmHJxMBXMzDsUXCVrlh6RpTOLQhngaq/0/CCnB5d4M1n2VC96SniDEQfplPe1uMyv/"
    "4OiTJST6JKCcHAjGKuL0DO6o+8c2Ad/+kWePLeHsubO2FteSanfuLqj7NuHmlGIlFGd8Y7PyeQaEM5KRAs/"
    "sqmDe7gMstk+sppbv33xsK4rcqTaARJtK9O1MM2Qffa+GWEFWNSggl6kQ87xE+Y/"
    "WLohzfeq9JUOy6JpzaBfN9IdrjNMTFWHB0CLS30F1JlOq+h/j0PB6MHbw/"
    "99Bx8CxN2UqvemSA0XEWFs6q5l1VXEtTxJVpN3opi5w/"
    "taZSYNOISF2oWU8lnxRMXmAMDqS336vBzMeP59c3uS8jyVTO2EwHPXFEkB5y+lADoCktW/"
    "lFQNl30ujiNwklR5mU7H07R6081v/"
    "DvzfYdkuRk20rwSJ+c9hkT8jYDNARuviAyceLVDBbxzfFQF00nasWk60yUFalBpdBfHDgtbz88NpVIcBL+"
    "4YUdE9ZiHwesOGM47nlBonMCIHTClgmSZN5OiFK/"
    "wjS6cF2SxfSEyojfoj48VSPPMQhd0d1JDlBoSIfTprVQl6+Bz5TsAbIV6G+/3aedi9ipGMxKHXFAAlKWvu2ir/"
    "rKN6FasJXc7BctR8hkmPmwmKuabkCB3QR0HtZyhrAGcBmloKXvLKVyCUHyLCbrhSmNsUy68F4IZ92hjke4bWIpzXGySN43"
    "W3jlnQSFYtTCHmxVLnyM/"
    "JOSLP5EysG3mH37hf4O2CH6Gv95ScksC2ipquZ6Q33s1TYzHBsexpBhiP2rCMyU4AUHb2xItve7xn3VTsFGxf7CBR5qqe2"
    "026FH/"
    "52d0upF5UpmUmePHWv1Sgx5mRjtBGq9rGa8TD9XlPWt1u3TUuOxpO7iKhul1Gw9kdJynBOrM+"
    "KVBn8Qgk9toNnqwQxVGkJ5b6aGycERjek48tHAYUXKWZfY1Gul6qxH1c01q/gNBRGo56YUwUzjaTUFz2/mcPzW+CFiH/"
    "5ZTDUhGL/ZwKyBEnEAlHcgedvXowG8Wn/tW2eDOfrrJ+MAHDzE5CRdkSuyLrbCDV8DShE4njjyZKBNNDcAxw/"
    "aJOLqpg8A+nqn0Fyh0SNDOhpFsDBuPNp7xURa4xxWSgd09Ssw8qgbG3EraLf/"
    "UXfEyH6HMSJPVaiPUhzxqeRlr+"
    "KtmkBHca2o7Bocxiu7bejINKs0hKwmUe4MTf8vYzPExnqajt5kaRaPChkHLOxObYEuQLm7EEJiRJxSJgR310p6yAZrNLR1"
    "styDHfP5RmARf6s9vFhwgDADSKP104JOkhq6aPhhG674YYr8MUjVCNnADZInwitUPSZTYZ1Gyn/"
    "F8OyMvzqD7BVX5UxIp8246xGOi8dasAwfWsvClc9+xg2sHrjaezFe51WpXo64eQ8n6Mwwty9dIZ+"
    "FAwuBEaEiVO5V7WNycZyW0nrOkVKgZxz3Jy1C0C6DEeajJTTRiZb6bi2XY6VPEfvulTq3ZHUdTJOlwr1uiSvGoj7P9BEZt"
    "bZ7gG4JZULbRLLul+ToJTC1RLcgXIt2P3FGFXe++"
    "BPzwsc9KUHO2aZSuW1tNl9EdHdizvjS5v0lnsKwHbTuaOnYcCXszH4sB8gRiBCQhOXG8guYStQ5NEqpE3bKbN0BiW9bZbZ"
    "DYwhlGgIp6zYknX0iuMcQVOnNX8riGctaVk6c1bL1YcrjnyI/yKrHqg+ALYU8iy/"
    "IqWrX12DBbBBCr6lLyZNxOcyJjNpKCNsaYczcVnFWIiFfWlDxs7PwsqLLZeod3CydWs03GTyLsOHQziaMcuCycyNzRAgqj"
    "G93T3SDPbm+tjfnl0hb9k1QALlWOBZ250Kc4jAtiZbr/"
    "MKypP8T+g+VjCI7qRPlpvsGbY9G6gwwkj8DgDztvsxk4p55mggG2B1kvkOV4B8beaMFujwnRFd3Yu8XYV/"
    "BZ2DeCPna0PhaQl2rw3uk17gmp8AIwlzLFISEsLVt982KmKjOTik+cP3Tp7E1aVni9j1GSfBf5gB7qQ3dowj/"
    "3CAk55SECdHKP+3nOJYqnunGZ7WAuo+ooBvJS6O54Cc2QoVFodxj5PWJv9CQlp3KLdBam404a2SCfSzfDIOJj++"
    "HmxroBitJaa+ZdE4phb5+1BkoLwg5Q8nGP8v5EG3IkuXLPC7KoX/thjWxSeIFS3U1MxMaKswEfvT4ZgD50caVcQZ/"
    "aOnKrbwANHhEK8wPFvqyrdWwhXr84EYloLh1CySfnk86p9ituJ778CcJpbRlnJIbBnJXCMYSQ==\n"
    "UzGJBd8BVbejpyaG6V76dtRbFrV0BGNYxrTrHe4JM5g2GLvz48NL+T/B\n";

/// The text of `.github/release-pq-dev.pub`, the dev key's post-quantum halves, trusted on the
/// dev channel only. A test pins the two equal.
inline constexpr std::string_view kDevPqKeys =
    "untrusted comment: helixscreen dev release post-quantum public keys\n"
    "TTgjRWD/"
    "qHa4OwYGMLekQeUVDPUzZO9urqyL3iJczCu5S5JygNX33zwtJI68rUH6qyzWU35uGJllHA0PK1p7sTEIokdkIHh0fc6rrQ"
    "xZrS+KkfGOtqXtLCq++7wG7cBwBYx7b/"
    "zb+"
    "sjJltKrBhVKrkLHpE6sTN8WcHZmsegiTTzRj3FnJnEFUti6sL8DdNtqd5EaHSIM2HOroFwZaJBaZvPSWw7AJruW0KeDZau"
    "5fUPuTB/"
    "MT0QI0J0cPaRa+zchQxplwi4eCPs4iM8PHB33y4n5N5C5WPbsQ+5RCdG7JvS5VjBlqwBfhto1+l1Rrv57+"
    "Gf4KYmM3lnNqiLT6liCOJ2zh6xkbDX3apixKFzmY2D6KS2q2yyW02gNeWW0UynW9eCy55ETneipK9PJJYj0VHuGC5dG0KK"
    "AwzTRvEwlyopBSvwiX/4L4K6szjdED6QeRtJWUUphmh0DJvfoQ3Vmlqp/C1Ie08nTk0DXZz4oXayZcmS126/"
    "jiN0Zlh1NpIQGmpVMjG5m04xacm1nAWIOe3dXGaIn52oYBvorBVpf9h+3M3ucXXB+8dD0xMR8NvNk+AnyfLVD3cCoQjP/"
    "2L5jy1RWyMhMuaHZCcPj97vDw5+CM0zpKjA/"
    "1L+G0QDQDIl1Xf6d9J+QD4PeAPFVrQn2DLzyyQ9NvYJ71uXTQuhQEuKSinvWCqpqyCPjS1BQ2YS/"
    "bXGmjyT+jdlKOHKQQr0x0hLYggQuN4jwVVW+kzymVKGQWfOd9hyd3zUhJwzQbtsU13AIHvBhIwbhb6D+"
    "tQm5hezPSbtt46umT1yJ+EANQbKEmQ4UiQm9PTYdgICoOvFYMKSeJkR4cUbT5KBSSTj+ruVfjna/"
    "L4phpV98oLVl72SHpWlU3ZPLWVgVaUdDXYsOp6NRjUlaLiRFQ5+wKYQv45v+"
    "qCGopCBNfDzCXW4WtMV49M0MlTaCHQkBja+g2+A1SO/biYAYOz0l0J5Nna5vLM8eaNjM2lCa+1m+t9XWumADX9KGK/"
    "74Ik4ONvdySPlzmxVWzYr/Kn4ogULDBR486aAAFWxOspb0vcxPooPLZz2rMwKU0nKqOBJ5CzApPzFHQlC9Dz2r/s8bW9/"
    "MI++oWKAp2nVRPjrBCMAj1MWoUd6M7uxbCuXKSystm5tdDAy7xm4xk9sv++"
    "sgIVFLM1TKBdV0IBIQ0dZTQD2cFxwKHMJ4C5BneN545B4KU8jBjeEa9kdr/o+ucUu7p/jgB84dsr33pr28B//"
    "bKgp2OS+ws+DHEjmF92VvNKn0+d6hrg/R08LEHLfeALCf5i9VIyoBUc7Qt5wKiivMjko/ybeU8N6IoDf6El25eeoT69/"
    "worYHceryT39t9kTAnVG/"
    "QZevdjtSGR6+Il5xByTIPbg78zaWko9Hn0Zf6URMVhaGrnF2GyxJE2xuxn5M3s42ktya2BvopcSf4bRJ5i7kE62I+"
    "pgd7Nn3sOStKY8XLrfMghIm6bYel7CFNQ+m6+6Dwhl2xwQk/"
    "BkrEYnvFEYZsc3e7LoZCQpOfIjYRuxvszzahJwR+aUCRYP/HGuF47nNwj9/"
    "ekmEcqqaFtS3ShAJI4feLsVASwnQMgj+wCN4pYiWdBcKsqfGHNJjW7cI63C1jUAWLlqcmyLmOlAFx5lbGcF4X0Q3z/"
    "4xazALBPZAeOgis/O4eyCt5uaa1RtfgOVA4T7zqeOihOOsJdVe89fVa9zBI2Lu/EK+bDwJu+qp6TY8Z/"
    "jUJ2eU9n7ZMEE2qZspSd6TVVDbtwy5VqwAhOuflKuMSNbn4kKQXzfto1aFeKRMtpj9XrTSy6Kb0K/"
    "J23enFPnU6TYCEzjJ/ioYe0HTQicKlaT22ZWrfu82bV1G8YQK/AYaOx75tmI/NB7s1xmxKPVaULFhQ3/"
    "fDV5tLAJKjCFKS1pLrsbjPEc3Eh80O93F8IADCyf4JMxLsjnqKe+5y803t7gSDkRVUjUCvXUkiapPx6/"
    "bSOID+pZETWxKGn+1rRjn77w37JRLFWI+XWvtS1wOggUSkDip47EWT90Y66w4NG0sI09x6MqGbe2+"
    "cxi2SDmFEn8q5pPD7qYJxfR2E5R3K9c8eHiykdybjEZiKh9+"
    "P2Jvze6oBKOzcSlbIt233oAijrQopIq68iS2NquhFgTTpnC1t6tdf0XNZm54Q6qaXEXaVztZKFSFuODbW0sR+"
    "xCXx4PmfQ9C/GKVUl/tbTCow+RIro/"
    "UnNDI9U4gdVDHBh3Y0JFX7+PpA9fWEEFG31GYFyndGUXIXMZ7SZCHkQkMNHWNYSAClZiCAEOW+"
    "dfGc4fTsR0lQj85Oylr765PwvzTy6pp0TGimPGmIGBjmONRDbKyCxjX4H4t1N9Z7zdK3yd1qIlBiPymj/"
    "Ak9mxwGgzrhyFA2ziG5P7MNJdfKaOA4Cq3MoVVbqGnzv65LjT4bUKhyk3euG24wO1zzxKgsGnt3UybyoNzG0EjBcJu8kHx"
    "PNSoSkYgtFp5h0v3ZAM8qPfdapPRdaff6Qt8PmIegucw4OjlufC8sfGHebsc8XquO8ZbLBpAt22JDNZsv2EEwhkLmIDbTL"
    "zTLbcGtbXuPXTgGcUBVZupi3KH8IFGQWlci36Ix8ngstVUR6+3QqtQ9FpAA/iJHDuzQQ/"
    "bir8bqoc2zr7Wb7npxoPbISaNkzOLO60rjeFCvUxOOfGyI5rWCnUG+rOoGlW5adt8K9Idj5ZNa+"
    "4zw5UDrql5OBpQdiz6KKM1xkH14lOsZDGOfa3jPDyVwIiAb2OfzUiDMHn3BJ/"
    "bzV30hAhO5xfKPFrrS5Y7AQoEpgTSXWQU0QSQiH3wZ8MtMOLP0qBLTjwiLMVYFSBi2pifadyhC8Zn3ymbH1XBKiOgQrzdB"
    "NWt+nYwdrAv54DZ+ZqN7979secXnzMZvaor5uHamRNKOkfC14UIQr7vCn2NNJkrA/"
    "iOIUttBlL0DvmQrmNyIpjvPj7Kil5lgGUhIEHiYtYmEAYoFcTRUqzMGsRvOAdA15YkXvssVgNj9XZtzLuwXAUbel5JFr22"
    "iquLtEHgmAzVYd8IOE0l3e5ZGAlJHT/hp0el0V8/EklpsbA/SkOhwzZBnZS1Po0xblnaaMHgI7Qj2rh6VyE8sQt/"
    "FwaFQzm+"
    "zJ8isA4vBKLyXOtRylvmJwZiXx42ox3oHwlTCRFk283RE1CFsekKn3D6YNVV1CiMxPxa7m5aJ6ljWfi17cCzSi0HPJaAL5"
    "8IXUxXQ9JLjfGGVtN3TzYbhwLZ8hspef5qPsuv09T0k18zq1lCBJaTnzzAElAiaeByI9wEuMwUzaf3T5YcnxLezsvUCvfh"
    "1F6/05VjyY2+NaiQbLWchlTGh/"
    "Gk6UaWfnysETpmPPrevYzktuZKFZzH4IIaMtL+qTT41WtTcXAyFfzsxHuSXTTy0AfCLgNhiqoHDla5Ons7tae0z4pZ/"
    "xeIUNKIHkp3o9Org6VQTBbPUL2BqtA5c5WJgUT3CYkqZ5ETntPZe03Ibw14vjiAuQ==\n"
    "UzEThxXh4kQlHfPILh3eadISJJhxnco76DCzHBE5WJ6rsssN2xs6E37o\n";

/// The keys a channel manifest may be signed with: @c release and @c release_pq on every
/// channel, @c dev and @c dev_pq on the dev channel only. An empty dev key trusts no second key.
/// Each @c *_pq is the text of a `.pub` file holding one key line per post-quantum algorithm.
struct ChannelKeys {
    std::string_view release;
    std::string_view dev;
    std::string_view release_pq;
    std::string_view dev_pq;
};

/// The keys this build trusts.
inline constexpr ChannelKeys kTrustedKeys{kReleasePublicKey, kDevPublicKey, kReleasePqKeys,
                                          kDevPqKeys};

/// A manifest's two signature files, as fetched: `<manifest>.minisig` and `<manifest>.pqsig`.
struct Signatures {
    std::string_view minisig;
    std::string_view pqsig;
};

/// The suffix of the post-quantum signature file published beside every signed manifest.
inline constexpr std::string_view kPqSignatureSuffix = ".pqsig";

/// The FIPS 204/205 context string every `.pqsig` signature is made with, so a signature made
/// for a release manifest is valid nowhere else.
inline constexpr std::string_view kPqContext = "helixscreen-release-v1";

/// The channel whose manifest is signed with the dev key as well as the release key.
inline constexpr std::string_view kDevChannel = "dev";

enum class Verdict {
    Ok,
    MalformedKey,         ///< the public key is not a minisign Ed25519 key
    MalformedDevKey,      ///< verify_channel_manifest(): the dev key is not a minisign Ed25519 key
    MalformedSignature,   ///< not the four-line .minisig layout, or bad base64 or lengths
    LegacySignature,      ///< signed without -H; refused
    WrongKey,             ///< signed by a key other than the one given
    BadSignature,         ///< the message or the trusted comment does not match the signature
    WrongChannel,         ///< the trusted comment does not name the channel checking it
    WrongRelease,         ///< verify_release_manifest(): signed for another tag, or not a
                          ///< per-release manifest
    MalformedPqKey,       ///< a trusted post-quantum key set lacks an algorithm or is not key lines
    MissingPqSignature,   ///< no `.pqsig`, or one without a line for every required algorithm
    MalformedPqSignature, ///< not the `.pqsig` layout, bad base64 or lengths, a repeated line
    PqCommentMismatch,    ///< the `.pqsig` and the `.minisig` sign different trusted comments
};

/// Whether @p minisig (the text of a .minisig file) is a valid prehashed signature over
/// @p message by @p public_key (the base64 key line of a minisign .pub file, or the whole
/// file's text).
Verdict verify(std::string_view message, std::string_view minisig, std::string_view public_key);

/// Whether @p pqsig (the text of a .pqsig file) carries a valid ML-DSA-87 and a valid
/// SLH-DSA-SHAKE-128f signature over @p message and @p trusted_comment, each by a key in one of
/// @p key_sets (texts of post-quantum `.pub` files; an empty one is skipped). Every non-empty
/// set must hold a key for each algorithm.
Verdict verify_pq(std::string_view message, std::string_view pqsig,
                  std::string_view trusted_comment,
                  std::initializer_list<std::string_view> key_sets);

/// Whether @p sigs are valid signatures over the manifest of @p channel ("stable", "beta",
/// "dev"): by keys.release and keys.release_pq on any channel, or keys.dev and keys.dev_pq on the
/// dev channel only, and with a trusted comment that is exactly
/// `file:manifest.json channel:<channel>`, so a manifest signed for one channel is refused on
/// another.
Verdict verify_channel_manifest(std::string_view message, const Signatures& sigs,
                                std::string_view channel, const ChannelKeys& keys);

/// The name of the per-release manifest attached to each GitHub release beside its zips,
/// with its signatures as `<name>.minisig` and `<name>.pqsig`.
inline constexpr std::string_view kReleaseManifestFile = "release-manifest.json";

/// Whether @p sigs are valid signatures over the per-release manifest of release @p tag
/// ("v1.2.0"), checked by a client on @p channel: by the keys verify_channel_manifest() takes
/// for @p channel, and with a trusted comment that is exactly
/// `file:release-manifest.json tag:<tag> channels:<list>`, where list is the comma-separated
/// channels the release was published to and names @p channel. A manifest signed for another
/// release is refused as WrongRelease, one whose channels leave @p channel out as WrongChannel.
Verdict verify_release_manifest(std::string_view message, const Signatures& sigs,
                                std::string_view tag, std::string_view channel,
                                const ChannelKeys& keys);

/// A short English description of @p v for logs and error text.
const char* describe(Verdict v);

} // namespace helix::release_signature
