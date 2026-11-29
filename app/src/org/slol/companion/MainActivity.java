/*
 * SL-OL companion: read the board's status, diagnostics and log (with real
 * clock times), save or share them, rename the board, and play its
 * find-my-device sound.
 * SPDX-License-Identifier: GPL-2.0-only
 *
 * Talks to the board over the Nordic UART Service (text commands, text
 * replies). It never asks for a faster connection interval: the board may
 * be sharing this phone's link with AndroidAPS, and retuning that link
 * costs battery and competes with pump traffic. Closing this app's GATT
 * client leaves AndroidAPS's connection alone.
 */
package org.slol.companion;

import android.Manifest;
import android.app.Activity;
import android.app.AlertDialog;
import android.bluetooth.BluetoothAdapter;
import android.bluetooth.BluetoothDevice;
import android.bluetooth.BluetoothGatt;
import android.bluetooth.BluetoothGattCallback;
import android.bluetooth.BluetoothGattCharacteristic;
import android.bluetooth.BluetoothGattDescriptor;
import android.bluetooth.BluetoothGattService;
import android.bluetooth.BluetoothManager;
import android.bluetooth.BluetoothProfile;
import android.bluetooth.le.BluetoothLeScanner;
import android.bluetooth.le.ScanCallback;
import android.bluetooth.le.ScanFilter;
import android.bluetooth.le.ScanResult;
import android.bluetooth.le.ScanSettings;
import android.content.Intent;
import android.content.SharedPreferences;
import android.content.pm.PackageManager;
import android.graphics.Insets;
import android.graphics.Typeface;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.os.ParcelUuid;
import android.text.InputFilter;
import android.text.InputType;
import android.util.TypedValue;
import android.view.Gravity;
import android.view.View;
import android.view.ViewGroup;
import android.view.WindowInsets;
import android.widget.Button;
import android.widget.EditText;
import android.widget.HorizontalScrollView;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;
import android.widget.Toast;

import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.text.SimpleDateFormat;
import java.util.ArrayList;
import java.util.Collections;
import java.util.Date;
import java.util.List;
import java.util.Locale;
import java.util.UUID;
import java.util.regex.Matcher;
import java.util.regex.Pattern;

public class MainActivity extends Activity {
	private static final UUID NUS_SERVICE = UUID.fromString("6e400001-b5a3-f393-e0a9-e50e24dcca9e");
	private static final UUID NUS_RX = UUID.fromString("6e400002-b5a3-f393-e0a9-e50e24dcca9e");
	private static final UUID NUS_TX = UUID.fromString("6e400003-b5a3-f393-e0a9-e50e24dcca9e");
	private static final UUID IPS_SERVICE = UUID.fromString("0235733b-99c5-4197-b856-69219c2a3845");
	private static final UUID IPS_CUSTOM_NAME = UUID.fromString("d93b2af0-1e28-11e4-8c21-0800200c9a66");
	private static final UUID CCCD = UUID.fromString("00002902-0000-1000-8000-00805f9b34fb");

	private static final int REQ_PERMS = 1;
	private static final int REQ_SAVE = 2;
	private static final int NAME_MAX = 29;
	private static final long SCAN_MS = 4000;
	/* A reply is complete once no more text has arrived for this long
	 * (the log has explicit start/end markers instead).
	 */
	private static final long QUIET_MS = 1200;

	private static final Pattern LOG_HEADER = Pattern.compile("--- log start, now \\[(\\d+):(\\d\\d):(\\d\\d)\\] ---");
	private static final Pattern LINE_STAMP = Pattern.compile("^\\[(\\d+):(\\d\\d):(\\d\\d)\\] (.*)$");

	private final Handler ui = new Handler(Looper.getMainLooper());
	private SharedPreferences prefs;

	private TextView deviceLine;
	private TextView output;
	private ScrollView outputScroll;
	private Button findButton;

	private BluetoothAdapter adapter;
	private BluetoothGatt gatt;
	private BluetoothGattCharacteristic nusRx;
	private boolean ready;
	private String pendingCommand;

	/* Reply being collected. */
	private final StringBuilder reply = new StringBuilder();
	private String replyCommand = "";
	private long logHeaderPhoneMs;
	private long logHeaderUptimeS = -1;
	private String shownText = "";
	private boolean findPlaying;

	private final Runnable quietDone = this::finishReply;

	@Override
	protected void onCreate(Bundle state) {
		super.onCreate(state);
		prefs = getSharedPreferences("slol", MODE_PRIVATE);
		BluetoothManager bm = getSystemService(BluetoothManager.class);
		adapter = bm != null ? bm.getAdapter() : null;
		buildUi();
		if (!hasPerms()) {
			requestPermissions(new String[] {
				Manifest.permission.BLUETOOTH_SCAN, Manifest.permission.BLUETOOTH_CONNECT
			}, REQ_PERMS);
		} else {
			connectRemembered();
		}
	}

	@Override
	protected void onDestroy() {
		super.onDestroy();
		closeGatt();
	}

	/* ------------------------------------------------------------------ UI */

	private int dp(int v) {
		return (int) TypedValue.applyDimension(TypedValue.COMPLEX_UNIT_DIP, v,
						       getResources().getDisplayMetrics());
	}

	private Button button(String label, View.OnClickListener l) {
		Button b = new Button(this);
		b.setText(label);
		b.setAllCaps(false);
		b.setOnClickListener(l);
		LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(0,
			ViewGroup.LayoutParams.WRAP_CONTENT, 1f);
		lp.setMargins(dp(2), dp(2), dp(2), dp(2));
		b.setLayoutParams(lp);
		return b;
	}

	private LinearLayout row(View... views) {
		LinearLayout r = new LinearLayout(this);
		r.setOrientation(LinearLayout.HORIZONTAL);
		for (View v : views) {
			r.addView(v);
		}
		return r;
	}

	private void buildUi() {
		LinearLayout root = new LinearLayout(this);
		root.setOrientation(LinearLayout.VERTICAL);
		/* Android 15 draws apps edge to edge: pad by the system bars so
		 * nothing sits under the status or navigation bar. The theme's
		 * action bar is hidden and replaced by this title.
		 */
		root.setOnApplyWindowInsetsListener((v, insets) -> {
			Insets b = insets.getInsets(WindowInsets.Type.systemBars()
						    | WindowInsets.Type.displayCutout());
			v.setPadding(dp(12) + b.left, dp(8) + b.top, dp(12) + b.right, dp(8) + b.bottom);
			return WindowInsets.CONSUMED;
		});
		if (getActionBar() != null) {
			getActionBar().hide();
		}

		TextView title = new TextView(this);
		title.setText("SL-OL");
		title.setTextSize(22);
		title.setTypeface(Typeface.DEFAULT_BOLD);
		root.addView(title);

		deviceLine = new TextView(this);
		deviceLine.setTextSize(15);
		deviceLine.setPadding(0, 0, 0, dp(6));
		root.addView(deviceLine);

		root.addView(row(button("Connect…", v -> chooseDevice()),
				 button("Status", v -> send("status")),
				 button("Diag", v -> send("diag"))));
		findButton = button("Play sound", v -> toggleFind());
		root.addView(row(button("Log", v -> send("log")), findButton,
				 button("Rename", v -> rename())));
		root.addView(row(button("Save", v -> save()), button("Share", v -> share()),
				 button("Disconnect", v -> disconnect())));

		output = new TextView(this);
		output.setTypeface(Typeface.MONOSPACE);
		output.setTextSize(11);
		output.setTextIsSelectable(true);
		output.setPadding(dp(4), dp(8), dp(4), dp(8));
		HorizontalScrollView hs = new HorizontalScrollView(this);
		hs.addView(output);
		outputScroll = new ScrollView(this);
		outputScroll.addView(hs);
		LinearLayout.LayoutParams lp = new LinearLayout.LayoutParams(
			ViewGroup.LayoutParams.MATCH_PARENT, 0, 1f);
		root.addView(outputScroll, lp);

		setContentView(root);
		showDevice("Not connected");
		setOutput("Tap Connect… to scan for your SL-OL board.\n\n"
			  + "Status: summary. Diag: crash history, temperature, memory.\n"
			  + "Log: the board's log with real clock times.\n"
			  + "Play sound: the board beeps so you can find it.\n"
			  + "Save / Share: export what's shown.");
	}

	private void showDevice(String text) {
		ui.post(() -> deviceLine.setText(text));
	}

	private void setOutput(String text) {
		shownText = text;
		ui.post(() -> {
			output.setText(text);
			outputScroll.post(() -> outputScroll.scrollTo(0, 0));
		});
	}

	private void toast(String text) {
		ui.post(() -> Toast.makeText(this, text, Toast.LENGTH_LONG).show());
	}

	/* --------------------------------------------------------- permissions */

	private boolean hasPerms() {
		return checkSelfPermission(Manifest.permission.BLUETOOTH_CONNECT) == PackageManager.PERMISSION_GRANTED
		       && checkSelfPermission(Manifest.permission.BLUETOOTH_SCAN) == PackageManager.PERMISSION_GRANTED;
	}

	@Override
	public void onRequestPermissionsResult(int code, String[] perms, int[] results) {
		super.onRequestPermissionsResult(code, perms, results);
		if (hasPerms()) {
			connectRemembered();
		} else {
			setOutput("Bluetooth permission is needed to talk to the board.");
		}
	}

	/* ------------------------------------------------------ device choice */

	private void connectRemembered() {
		String addr = prefs.getString("address", null);
		if (addr != null && adapter != null && BluetoothAdapter.checkBluetoothAddress(addr)) {
			connect(adapter.getRemoteDevice(addr));
		}
	}

	/* Candidates: devices already connected to this phone (the board stops
	 * advertising while AndroidAPS is connected, so a scan alone would
	 * miss it), plus anything advertising the RileyLink service.
	 */
	@SuppressWarnings("MissingPermission")
	private void chooseDevice() {
		if (!hasPerms() || adapter == null) {
			toast("Bluetooth not available");
			return;
		}
		final List<BluetoothDevice> found = new ArrayList<>();
		BluetoothManager bm = getSystemService(BluetoothManager.class);
		for (BluetoothDevice d : bm.getConnectedDevices(BluetoothProfile.GATT)) {
			found.add(d);
		}
		final BluetoothLeScanner scanner = adapter.getBluetoothLeScanner();
		final ScanCallback cb = new ScanCallback() {
			@Override
			public void onScanResult(int type, ScanResult r) {
				BluetoothDevice d = r.getDevice();
				for (BluetoothDevice f : found) {
					if (f.getAddress().equals(d.getAddress())) {
						return;
					}
				}
				found.add(d);
			}
		};
		if (scanner != null) {
			ScanFilter f = new ScanFilter.Builder().setServiceUuid(new ParcelUuid(IPS_SERVICE)).build();
			ScanSettings s = new ScanSettings.Builder()
				.setScanMode(ScanSettings.SCAN_MODE_LOW_LATENCY).build();
			scanner.startScan(Collections.singletonList(f), s, cb);
		}
		setOutput("Looking for boards…");
		ui.postDelayed(() -> {
			if (scanner != null) {
				scanner.stopScan(cb);
			}
			if (found.isEmpty()) {
				setOutput("No board found. Is it switched on and in range?");
				return;
			}
			String[] labels = new String[found.size()];
			for (int i = 0; i < found.size(); i++) {
				String n = found.get(i).getName();
				labels[i] = (n != null ? n : "(no name)") + "\n" + found.get(i).getAddress();
			}
			new AlertDialog.Builder(this)
				.setTitle("Choose your board")
				.setItems(labels, (dlg, which) -> {
					BluetoothDevice d = found.get(which);
					prefs.edit().putString("address", d.getAddress()).apply();
					connect(d);
				})
				.show();
		}, SCAN_MS);
	}

	/* ---------------------------------------------------------------- GATT */

	@SuppressWarnings("MissingPermission")
	private void connect(BluetoothDevice d) {
		closeGatt();
		String n = d.getName();
		showDevice("Connecting to " + (n != null ? n : d.getAddress()) + "…");
		/* autoConnect = true (a background connection), the same kind
		 * AndroidAPS uses. With a direct connection (false), Android
		 * tears the shared link down when this app disconnects, and
		 * AndroidAPS's connection has to re-create it -- a ~100 ms drop
		 * that aborts any pump command in flight. A background
		 * connection never owns the link, so closing it can't drop
		 * AndroidAPS. When AndroidAPS already holds the link this
		 * still connects at once; otherwise it may take a few seconds.
		 */
		gatt = d.connectGatt(this, true, callback, BluetoothDevice.TRANSPORT_LE);
	}

	/* Closes only this app's GATT client. On a link shared with
	 * AndroidAPS, Android keeps the link up for AndroidAPS.
	 */
	private void disconnect() {
		if (gatt == null) {
			showDevice("Not connected");
			return;
		}
		closeGatt();
		pendingCommand = null;
		showDevice("Disconnected (AndroidAPS stays connected)");
	}

	@SuppressWarnings("MissingPermission")
	private void closeGatt() {
		ready = false;
		nusRx = null;
		if (gatt != null) {
			gatt.disconnect();
			gatt.close();
			gatt = null;
		}
	}

	private final BluetoothGattCallback callback = new BluetoothGattCallback() {
		@Override
		@SuppressWarnings("MissingPermission")
		public void onConnectionStateChange(BluetoothGatt g, int status, int state) {
			if (state == BluetoothProfile.STATE_CONNECTED) {
				/* Larger MTU only speeds up the log; no interval change. */
				if (!g.requestMtu(247)) {
					g.discoverServices();
				}
			} else if (state == BluetoothProfile.STATE_DISCONNECTED) {
				ready = false;
				nusRx = null;
				showDevice("Disconnected" + (status != 0 ? " (status " + status + ")" : ""));
			}
		}

		@Override
		@SuppressWarnings("MissingPermission")
		public void onMtuChanged(BluetoothGatt g, int mtu, int status) {
			g.discoverServices();
		}

		@Override
		@SuppressWarnings("MissingPermission")
		public void onServicesDiscovered(BluetoothGatt g, int status) {
			BluetoothGattService nus = g.getService(NUS_SERVICE);
			if (nus == null) {
				showDevice("Connected, but this board's firmware has no log service");
				return;
			}
			nusRx = nus.getCharacteristic(NUS_RX);
			BluetoothGattCharacteristic tx = nus.getCharacteristic(NUS_TX);
			if (nusRx == null || tx == null) {
				showDevice("Connected, but the log service is incomplete");
				return;
			}
			g.setCharacteristicNotification(tx, true);
			BluetoothGattDescriptor d = tx.getDescriptor(CCCD);
			if (d == null) {
				showDevice("Connected, but notifications are unavailable");
				return;
			}
			if (Build.VERSION.SDK_INT >= 33) {
				g.writeDescriptor(d, BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE);
			} else {
				d.setValue(BluetoothGattDescriptor.ENABLE_NOTIFICATION_VALUE);
				g.writeDescriptor(d);
			}
		}

		@Override
		@SuppressWarnings("MissingPermission")
		public void onDescriptorWrite(BluetoothGatt g, BluetoothGattDescriptor d, int status) {
			ready = true;
			String n = g.getDevice().getName();
			showDevice("Connected: " + (n != null ? n : g.getDevice().getAddress()));
			String cmd = pendingCommand;
			pendingCommand = null;
			ui.post(() -> send(cmd != null ? cmd : "status"));
		}

		@Override
		public void onCharacteristicChanged(BluetoothGatt g, BluetoothGattCharacteristic c, byte[] value) {
			received(c, value);
		}

		@Override
		@SuppressWarnings("deprecation")
		public void onCharacteristicChanged(BluetoothGatt g, BluetoothGattCharacteristic c) {
			received(c, c.getValue());
		}

		@Override
		@SuppressWarnings("MissingPermission")
		public void onCharacteristicWrite(BluetoothGatt g, BluetoothGattCharacteristic c, int status) {
			if (IPS_CUSTOM_NAME.equals(c.getUuid())) {
				toast(status == BluetoothGatt.GATT_SUCCESS
				      ? "Renamed. The board reconnects under its new name."
				      : "Rename failed (status " + status + ")");
			}
		}
	};

	@SuppressWarnings({"MissingPermission", "deprecation"})
	private boolean write(BluetoothGattCharacteristic c, byte[] value) {
		if (gatt == null) {
			return false;
		}
		if (Build.VERSION.SDK_INT >= 33) {
			return gatt.writeCharacteristic(c, value, BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT)
			       == BluetoothGatt.GATT_SUCCESS;
		}
		c.setWriteType(BluetoothGattCharacteristic.WRITE_TYPE_DEFAULT);
		c.setValue(value);
		return gatt.writeCharacteristic(c);
	}

	/* ------------------------------------------------------------ commands */

	private void send(String cmd) {
		if (!ready || nusRx == null) {
			pendingCommand = cmd;
			if (gatt == null) {
				connectRemembered();
				if (gatt == null) {
					toast("Pick your board first (Connect…)");
				}
			}
			return;
		}
		ui.removeCallbacks(quietDone);
		reply.setLength(0);
		replyCommand = cmd;
		logHeaderUptimeS = -1;
		if (cmd.equals("log")) {
			setOutput("Reading the log…");
		}
		if (!write(nusRx, cmd.getBytes(StandardCharsets.US_ASCII))) {
			toast("Couldn't send the command; try again");
		}
	}

	private void received(BluetoothGattCharacteristic c, byte[] value) {
		if (!NUS_TX.equals(c.getUuid()) || value == null) {
			return;
		}
		final String chunk = new String(value, StandardCharsets.ISO_8859_1);
		ui.post(() -> {
			reply.append(chunk);
			ui.removeCallbacks(quietDone);
			if (replyCommand.equals("log")) {
				if (logHeaderUptimeS < 0) {
					Matcher m = LOG_HEADER.matcher(reply);
					if (m.find()) {
						logHeaderPhoneMs = System.currentTimeMillis();
						logHeaderUptimeS = Long.parseLong(m.group(1)) * 3600
								   + Long.parseLong(m.group(2)) * 60
								   + Long.parseLong(m.group(3));
					}
				}
				if (reply.indexOf("--- log end ---") >= 0) {
					finishReply();
					return;
				}
			}
			ui.postDelayed(quietDone, QUIET_MS);
		});
	}

	private void finishReply() {
		ui.removeCallbacks(quietDone);
		String text = reply.toString().replace("\r", "");
		if (replyCommand.equals("log")) {
			text = withClockTimes(text);
		}
		setOutput(text);
	}

	/* Rewrites "[h:mm:ss] ..." uptime stamps as phone clock times, using
	 * the header's "now" uptime received at a known phone time. Only lines
	 * from the current boot (after the last "=== boot" marker) can be
	 * converted; earlier ones keep their uptime and are marked.
	 */
	private String withClockTimes(String text) {
		String[] lines = text.split("\n");
		int lastBoot = -1;
		for (int i = 0; i < lines.length; i++) {
			if (lines[i].contains("=== boot")) {
				lastBoot = i;
			}
		}
		SimpleDateFormat fmt = new SimpleDateFormat("HH:mm:ss", Locale.getDefault());
		SimpleDateFormat day = new SimpleDateFormat("yyyy-MM-dd HH:mm:ss", Locale.getDefault());
		StringBuilder out = new StringBuilder();
		if (logHeaderUptimeS >= 0) {
			out.append("Log read ").append(day.format(new Date(logHeaderPhoneMs)))
			   .append(" (board uptime ").append(logHeaderUptimeS / 3600).append('h')
			   .append(String.format(Locale.US, "%02dm", (logHeaderUptimeS / 60) % 60))
			   .append(")\nTimes are phone clock; lines before the last reboot keep the board's uptime.\n\n");
		}
		for (int i = 0; i < lines.length; i++) {
			String line = lines[i];
			if (line.startsWith("--- log")) {
				continue;
			}
			Matcher m = LINE_STAMP.matcher(line);
			if (m.matches() && logHeaderUptimeS >= 0 && lastBoot >= 0 && i >= lastBoot) {
				long up = Long.parseLong(m.group(1)) * 3600 + Long.parseLong(m.group(2)) * 60
					  + Long.parseLong(m.group(3));
				long when = logHeaderPhoneMs - (logHeaderUptimeS - up) * 1000L;
				out.append(fmt.format(new Date(when))).append("  ").append(m.group(4)).append('\n');
			} else if (m.matches()) {
				out.append("(earlier boot) ").append(line).append('\n');
			} else if (!line.isEmpty()) {
				out.append(line).append('\n');
			}
		}
		return out.toString();
	}

	/* -------------------------------------------------------------- find */

	private void toggleFind() {
		if (findPlaying) {
			send("find stop");
			findPlaying = false;
			findButton.setText("Play sound");
			return;
		}
		send("find");
		findPlaying = true;
		findButton.setText("Stop sound");
		ui.postDelayed(() -> {
			findPlaying = false;
			findButton.setText("Play sound");
		}, 20000);
	}

	/* ------------------------------------------------------------ rename */

	private void rename() {
		if (!ready || gatt == null) {
			toast("Connect to the board first");
			return;
		}
		final EditText input = new EditText(this);
		input.setInputType(InputType.TYPE_CLASS_TEXT);
		input.setFilters(new InputFilter[] {new InputFilter.LengthFilter(NAME_MAX)});
		input.setHint("leave empty for the default name");
		new AlertDialog.Builder(this)
			.setTitle("Rename board")
			.setMessage("Up to " + NAME_MAX + " characters. The board briefly disconnects "
				    + "(AndroidAPS reconnects by itself). Pairing is by address, so "
				    + "AndroidAPS keeps working.")
			.setView(input)
			.setPositiveButton("Rename", (d, w) -> doRename(input.getText().toString().trim()))
			.setNegativeButton("Cancel", null)
			.show();
	}

	private void doRename(String name) {
		BluetoothGattService ips = gatt != null ? gatt.getService(IPS_SERVICE) : null;
		BluetoothGattCharacteristic c = ips != null ? ips.getCharacteristic(IPS_CUSTOM_NAME) : null;
		if (c == null) {
			toast("This board can't be renamed");
			return;
		}
		/* ASCII only, so the name never splits a character at the limit. */
		StringBuilder clean = new StringBuilder();
		for (char ch : name.toCharArray()) {
			clean.append(ch >= 0x20 && ch < 0x7F ? ch : '_');
		}
		if (!write(c, clean.toString().getBytes(StandardCharsets.US_ASCII))) {
			toast("Couldn't send the new name; try again");
		}
	}

	/* ------------------------------------------------------ save / share */

	private String exportName() {
		return "slol-" + replyCommandOr("output") + "-"
		       + new SimpleDateFormat("yyyyMMdd-HHmm", Locale.US).format(new Date()) + ".txt";
	}

	private String replyCommandOr(String fallback) {
		String c = replyCommand.isEmpty() ? fallback : replyCommand.split(" ")[0];
		return c.replaceAll("[^a-z]", "");
	}

	private void save() {
		Intent i = new Intent(Intent.ACTION_CREATE_DOCUMENT);
		i.addCategory(Intent.CATEGORY_OPENABLE);
		i.setType("text/plain");
		i.putExtra(Intent.EXTRA_TITLE, exportName());
		startActivityForResult(i, REQ_SAVE);
	}

	@Override
	protected void onActivityResult(int code, int result, Intent data) {
		super.onActivityResult(code, result, data);
		if (code != REQ_SAVE || result != RESULT_OK || data == null || data.getData() == null) {
			return;
		}
		Uri uri = data.getData();
		try (OutputStream os = getContentResolver().openOutputStream(uri)) {
			if (os != null) {
				os.write(shownText.getBytes(StandardCharsets.UTF_8));
			}
			toast("Saved");
		} catch (Exception e) {
			toast("Save failed: " + e.getMessage());
		}
	}

	private void share() {
		Intent i = new Intent(Intent.ACTION_SEND);
		i.setType("text/plain");
		i.putExtra(Intent.EXTRA_SUBJECT, exportName());
		i.putExtra(Intent.EXTRA_TEXT, shownText);
		startActivity(Intent.createChooser(i, "Share"));
	}
}
