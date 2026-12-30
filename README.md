# AUREUS

A minimalist desktop currency widget for Windows 10 written in pure C++ using Win32 API and GDI+.
<img width="1594" height="848" alt="Aureus" src="https://github.com/user-attachments/assets/d5d9cbfc-d9b6-44b8-ad12-95725b80cc8d" />



Its transparent background, thin rounded border, and crisp typography make the widget look very stylish on any desktop. It stays out of the way of your active windows and does not distract from work. At the same time, the application is extremely gentle on system resources: on Windows 10, AUREUS consumes only 0.5 to 2 MB of RAM and puts virtually zero load on the processor.

The widget primarily monitors the Belarusian market, tracking five currencies: BYN, USD, EUR, RUB, and CNY. Data is fetched directly from official sources:

1. Commercial buy and sell rates from Belarusian banks (via Belarusbank) for real-world transactions.
2. Official rates from the National Bank of the Republic of Belarus for accurate cross-rates between global currencies.

In its compact state, the widget displays three primary currencies, and clicking the bottom button expands it to show all five. On startup, the last saved values are loaded immediately from a local cache, so the figures are visible right away even before an internet connection is established.

Everything is controlled via the right-click context menu. You can choose the target conversion currency, switch the interface language between Russian and English, customize the text and border color, force a data refresh, or lock the window position on the screen.

The ready-to-use Aureus.exe executable is available for direct download in the Releases tab without needing to unpack any archives or install anything. Simply download the file and run it.

The author is fully confident in the proper and stable operation of the application, though given the nature of third-party network services and varying system configurations, assumes no responsibility for any potential technical nuances or data discrepancies, the likelihood of which has been kept to a minimum.

This project is distributed under the MIT License.
