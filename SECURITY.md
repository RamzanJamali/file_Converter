# Security Policy

## Supported versions

Security fixes are applied to the `main` branch and included in
the latest GitHub Release. Older releases are not patched; please
upgrade to the latest release to receive fixes.

## Reporting a vulnerability

Please report suspected vulnerabilities privately through GitHub
Private Vulnerability Reporting: open the repository's
**Security** tab and choose **Report a vulnerability**
(Advisories). Do not open a public issue for security reports,
and do not include personal contact details in public artefacts.

Reports are handled on a best-effort basis by the maintainer:
acknowledgement and triage timelines are not guaranteed, but
valid reports will be investigated and fixed in `main` and the
next release where feasible.

## Notes

- Test fixture passwords in `tests/` (e.g. the AES-256 fixture in
  `tests/fixtures/encrypted_secret123.pdf`, passwords
  `secret123`/`owner123`) are public test data, not credentials.
- User-supplied passwords for encrypted documents are only ever
  held in memory for a single conversion and are never written
  to `FileConverter.ini` or any other file.
