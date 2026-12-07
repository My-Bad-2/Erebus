import sys
import tarfile


def main() -> int:
    out_path = sys.argv[1]
    entries = sys.argv[2:]

    with tarfile.open(out_path, "w", format=tarfile.USTAR_FORMAT) as tf:
        for spec in entries:
            src, arcname = spec.split("=", 1)
            info = tf.gettarinfo(src, arcname=arcname)
            info.uid = 0
            info.gid = 0
            info.uname = ""
            info.gname = ""
            info.mtime = 0
            info.mode = 0o644  # Optional: normalize file permissions

            if info.isreg():
                with open(src, "rb") as f:
                    tf.addfile(info, f)
            else:
                tf.addfile(info)

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
